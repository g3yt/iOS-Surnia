/*
 * MSMSoftAES: an IOAESAccelerator that does AES-CBC in software.
 *
 * The iPhone's AES engine (AppleCDMA's CDMAAES on the A5) holds two keys
 * software never sees: the GID key, shared by one SoC model, and the UID
 * key, fused per device. AppleKeyStore waits, with no timeout, for an
 * IOAESAccelerator to wrap and unwrap the keybag's class keys with the
 * UID; until one appears, securityd, lockdownd and everything behind them
 * (backboardd, SpringBoard) block on it (docs/MILESTONE-2.md, run 54).
 * The MSM8916 has no such engine that iOS could use, so this class
 * provides the IOAESAccelerator interface with:
 *
 *   - keys given by the caller (key id 0), 128, 192 or 256 bits;
 *   - key id 2000, the UID, as a STAND-IN: AES-256 key derived from
 *     /chosen "unique-chip-id", which the shim fills from the phone's
 *     serial number. It is the same on every boot of one phone and
 *     differs between phones, but anyone who knows the serial can
 *     compute it: data protection on this port does not resist an
 *     attacker with the phone. Nothing on it is meant to be secret.
 *   - the derived keys 2101 (0x835), 2201, 2202, 2203: IOAESAccelerator's
 *     start makes them by encrypting a seed table with key 2000. The
 *     seeds below are this port's own, not Apple's: no data encrypted
 *     with a real phone's keys exists here to be compatible with.
 *   - no GID key (1000-1006), no UID+ (2001; IOAESAccelerator's default
 *     answer to "is UID+ there" is no, and AppleKeyStore asks), no
 *     scrambler key (3000): those requests fail with kIOReturnUnsupported.
 *
 * The family base class does the rest: the user client and /dev/aes_0,
 * the command pool, gate and queue, and registerService. A request comes
 * to this class through one of two hooks (slot numbers in the enum):
 * the "fast path", which IOAESAccelerator::submit tries first for every
 * synchronous request no longer than this+0x6c (set to the family's
 * maximum, 512 KiB, so every synchronous request takes it), and the
 * per-quantum hook used for asynchronous requests. Both run in the
 * command gate, so one buffer and one key schedule per instance serve all
 * requests. Interface read from IOCryptoAcceleratorFamily 1.0.1 and
 * AppleCDMA (10B329 N94; docs/MILESTONE-2.md, run 55).
 */
#include "kern.h"
#include "msmfb.h"
#include "aes.h"

/* IOAESAccelerator vtable slots (IOService's 206, then the family's). */
enum {
    VT_AES_HAS_KEY = 209,        /* hasKey(id): AppleKeyStore asks about UID+ (2001) first */
    VT_AES_QUANTUM = 210,        /* performAESQuantum(cmd): process cmd->quantum bytes, then 211 */
    VT_AES_QUANTUM_DONE = 211,   /* quantumDone(cmd): advance, complete or start the next quantum */
    VT_AES_FAST = 212,           /* whole synchronous request; kIOReturnNotAligned = "use the queue" */
    VT_AES_SLOTS = 217,
};
#define SIZEOF_IOAES 0xb0u

/* IOAESAccelerator fields a subclass sets before IOAESAccelerator::start. */
#define AESF_SEEDS       0x60u   /* const struct seed * */
#define AESF_NSEEDS_SR   0x64u   /* seed count when the provider has no "SecureRoot" function */
#define AESF_NSEEDS      0x68u   /* seed count otherwise */
#define AESF_FAST_MAX    0x6cu   /* longest request for the fast path */
#define AESF_ALIGN       0x70u   /* buffer alignment the engine needs (performAES checks it) */
#define AES_MAX_REQUEST  0x80000u   /* IOAESAccelerator::performAES's own limit */

/* The key a request names (performAES's key argument). */
struct aes_keyinfo {
    uint32_t bits;
    uint8_t key[32];
    uint32_t id;               /* 0: key[] is the key; else a hardware key */
};
#define KEY_UID 2000u

/* IOAESAcceleratorCommand (an IOCommand, 0x48 bytes from its pool). */
struct aes_cmd {
    uint8_t iocommand[16];     /* IOCommand + its queue link */
    void *plain_md;            /* 0x10 */
    void *cipher_md;           /* 0x14 */
    uint32_t length;           /* 0x18 */
    uint8_t *iv;               /* 0x1c: 16 bytes, the caller's */
    uint32_t op;               /* 0x20: see run() */
    const struct aes_keyinfo *key;   /* 0x24 */
    uint32_t plain_off;        /* 0x28 */
    uint32_t cipher_off;       /* 0x2c */
    uint32_t max_quantum;      /* 0x30 */
    uint32_t done;             /* 0x34: bytes processed by earlier quanta */
    uint32_t quantum;          /* 0x38: this quantum */
    IOReturn status;           /* 0x3c */
    void *completion, *param;  /* 0x40, 0x44: none = synchronous */
};
_Static_assert(sizeof(struct aes_cmd) == 0x48, "IOAESAcceleratorCommand");

struct seed {
    uint32_t id, from;
    uint8_t data[16];
};

/* Derived keys: id, the key they are made with, and the seed it encrypts. */
static const struct seed seeds[] = {
    { 0x835, KEY_UID, "surnia key 0835" },
    { 0x899, KEY_UID, "surnia key 0899" },
    { 0x89a, KEY_UID, "surnia key 089a" },
    { 0x89b, KEY_UID, "surnia key 089b" },
};
#define NSEEDS (sizeof(seeds) / sizeof(seeds[0]))

#define BUF_BYTES 4096u

struct softaes {
    vfn *vptr;
    uint8_t base[SIZEOF_IOAES - sizeof(vfn *)];
    uint32_t nlogged;          /* requests logged so far (see log_request) */
    uint8_t uid[32];
    uint8_t chain[16];         /* CBC chaining value between quanta */
    uint8_t *buf;
    struct aes_key ks;
};

#define FIELD(a, off) (*(uint32_t *)((uint8_t *)(a) + (off)))

static void wipe(void *p, size_t n)
{
    volatile uint8_t *v = p;
    while (n--)
        *v++ = 0;
}

/*
 * Process len bytes of the request, starting from bytes in. op 0 and 2
 * encrypt (plain -> cipher), 1 and 3 decrypt (cipher -> plain); 0 and 1
 * also leave the last ciphertext block in the caller's IV, for the next
 * call to continue the chain (as CDMAAES does), 2 and 3 do not.
 */
static IOReturn run(struct softaes *a, struct aes_cmd *c, uint32_t from, uint32_t len)
{
    if (c->op > 3 || ((from | len) & (AES_BLOCK - 1)) || from + len > c->length || from + len < from)
        return kIOReturnBadArgument;
    int decrypt = c->op & 1;
    const uint8_t *key;
    unsigned bits;
    if (c->key->id == 0) {
        key = c->key->key;
        bits = c->key->bits;
    } else if (c->key->id == KEY_UID) {
        key = a->uid;
        bits = 256;
    } else {
        return kIOReturnUnsupported;
    }
    if ((decrypt ? aes_set_decrypt_key : aes_set_encrypt_key)(&a->ks, key, bits))
        return kIOReturnBadArgument;
    if (from == 0)
        memcpy(a->chain, c->iv, AES_BLOCK);

    void *src = decrypt ? c->cipher_md : c->plain_md;
    void *dst = decrypt ? c->plain_md : c->cipher_md;
    uint32_t soff = (decrypt ? c->cipher_off : c->plain_off) + from;
    uint32_t doff = (decrypt ? c->plain_off : c->cipher_off) + from;
    IOReturn rc = kIOReturnSuccess;
    for (uint32_t done = 0; done < len;) {
        uint32_t n = len - done < BUF_BYTES ? len - done : BUF_BYTES;
        if (IOMemoryDescriptor_readBytes(src, soff + done, a->buf, n) != n) {
            rc = kIOReturnIOError;
            break;
        }
        if (decrypt)
            aes_cbc_decrypt(&a->ks, a->chain, a->buf, a->buf, n);
        else
            aes_cbc_encrypt(&a->ks, a->chain, a->buf, a->buf, n);
        if (IOMemoryDescriptor_writeBytes(dst, doff + done, a->buf, n) != n) {
            rc = kIOReturnIOError;
            break;
        }
        done += n;
    }
    if (rc == kIOReturnSuccess && c->op < 2)
        memcpy(c->iv, a->chain, AES_BLOCK);
    wipe(&a->ks, sizeof(a->ks));
    wipe(a->buf, BUF_BYTES);
    return rc;
}

/*
 * The first requests, one line each: who uses the engine, with which key,
 * and how it went. IOAESAccelerator::start's own five (the four seed keys
 * and CrashReporter-ID) come first; AppleKeyStore's follow once it has
 * found the service. Run 57 could not tell whether AppleKeyStore got that
 * far; this answers it on screen.
 */
#define LOG_REQUESTS 16u

static void log_request(struct softaes *a, const struct aes_cmd *c, IOReturn rc)
{
    if (a->nlogged >= LOG_REQUESTS)
        return;
    a->nlogged++;
    IOLog("MSMSoftAES: #%u key %u (%u bits) op %u, %u bytes%s: %x\n", a->nlogged, c->key->id, c->key->bits, c->op,
          c->length, c->completion ? ", async" : "", rc);
}

/* slot 212: the whole of a synchronous request, in the caller's gate */
static IOReturn sa_fast(struct softaes *a, struct aes_cmd *c)
{
    IOReturn rc = run(a, c, 0, c->length);
    log_request(a, c, rc);
    return rc;
}

/* slot 210: one quantum of a queued request; done here, so report it done */
static IOReturn sa_quantum(struct softaes *a, struct aes_cmd *c)
{
    c->status = run(a, c, c->done, c->quantum);
    if (c->status || c->done + c->quantum >= c->length)
        log_request(a, c, c->status);
    VCALL(a, VT_AES_QUANTUM_DONE, void (*)(void *, void *))(a, c);
    return kIOReturnSuccess;
}

/*
 * slot 209: is hardware key `id` there? Only for UID+ (2001), which this
 * class does not have; the base class answers no for every key. Logged
 * once: AppleKeyStore asks right after its waitForService for this class
 * returns, so the line proves it found the service.
 */
static int sa_has_key(struct softaes *a, uint32_t id)
{
    static int told;
    if (!told) {
        told = 1;
        IOLog("MSMSoftAES: a client found the service (asked for key %u: not here)\n", id);
    }
    return 0;
}

/* ---- the stand-in UID ---- */

static uint64_t unique_chip_id(void)
{
    void *chosen = IORegistryEntry_fromPath("/chosen", gIODTPlane, 0, 0, 0);
    if (!chosen)
        return 0;
    const void *d =
        OSMetaClassBase_safeMetaCast(IORegistryEntry_getProperty(chosen, "unique-chip-id"), OSData_gMetaClass);
    uint64_t id = 0;
    if (d && OSData_getLength(d) >= 8) {
        const uint8_t *b = OSData_getBytesNoCopy(d);
        for (int i = 0; i < 8; i++)
            id |= (uint64_t)b[i] << (8 * i);
    }
    os_release(chosen);
    return id;
}

/* ---- IOService ---- */

/*
 * Run 58: the service registered and served IOAESAccelerator::start's own
 * requests, but AppleKeyStore's waitForService(serviceMatching(
 * "IOAESAccelerator")) never returned. That call returns only once IOKit's
 * matching has finished with the service (kIOServiceMatchedState), which
 * runs on IOKit's config threads after registerService. This thread logs,
 * for 90 s and only when something changes, this service's state bits
 * (2 registered, 4 matched, 8 first published), its busy count, the busy
 * count of the registry root (nonzero: matching still running somewhere),
 * and whether a lookup by class finds the service. TODO(aes-match): drop
 * it once AppleKeyStore gets the service.
 */
#define KIOSERVICE_MATCHED 0x4u

/*
 * Run 59: the service was matched within a second, but the registry root
 * stayed busy (1) for all 90 s: some service's matching or start never
 * finishes. Busy counts add up toward the root, so the services listed
 * here run from the root down to the one that is stuck (the deepest).
 */
static void list_busy(int t)
{
    void *it = IORegistryIterator_iterateOver(gIOServicePlane, kIORegistryIterateRecursively);
    if (!it)
        return;
    IOLog("MSMSoftAES: %ds: busy services (depth name class busy):\n", t);
    unsigned n = 0;
    for (void *e; (e = IORegistryIterator_getNextObject(it)) != 0 && n < 16;) {
        uint32_t busy = IOService_getBusyState(e);
        if (!busy)
            continue;
        n++;
        const void *meta = VCALL(e, VT_GETMETACLASS, const void *(*)(const void *))(e);
        IOLog("  %u %s %s %u\n", IORegistryEntry_getDepth(e, gIOServicePlane),
              IORegistryEntry_getName(e, gIOServicePlane), meta ? OSMetaClass_getClassName(meta) : "?", busy);
    }
    os_release(it);
}

static void match_watch(void *arg, int wait_result)
{
    struct softaes *a = arg;
    uint32_t last[4] = { ~0u, ~0u, ~0u, ~0u };
    for (int t = 0; t <= 90; t++) {
        uint32_t now[4];
        now[0] = IOService_getState(a);
        now[1] = IOService_getBusyState(a);
        now[2] = IOService_getBusyState(IOService_getServiceRoot());
        void *m = IOService_serviceMatching("IOAESAccelerator", 0);
        void *found = m ? IOService_copyMatchingService(m) : 0;
        now[3] = found == a ? 1 : found ? 2 : 0;
        if (found)
            os_release(found);
        if (m)
            os_release(m);
        if (now[0] != last[0] || now[1] != last[1] || now[2] != last[2] || now[3] != last[3]) {
            IOLog("MSMSoftAES: %ds: state %x, busy %u, root busy %u, lookup %s\n", t, now[0], now[1], now[2],
                  now[3] == 1 ? "finds it" : now[3] ? "finds another" : "finds nothing");
            for (int i = 0; i < 4; i++)
                last[i] = now[i];
        }
        if ((now[0] & KIOSERVICE_MATCHED) && now[3] == 1 && now[2] == 0)
            break;
        if ((t == 10 || t == 60) && now[2])
            list_busy(t);
        IOSleep(1000);
    }
    os_release(a);
    thread_terminate(current_thread());
}

static int sa_start(struct softaes *a, void *provider)
{
    a->buf = IOMalloc(BUF_BYTES);
    if (!a->buf)
        return 0;
    uint64_t chip = unique_chip_id();
    aes_standin_uid(chip, a->uid);
    if (chip)
        IOLog("MSMSoftAES: software AES-CBC; stand-in UID key from unique-chip-id (not secret)\n");
    else
        IOLog("MSMSoftAES: software AES-CBC; no unique-chip-id, so the stand-in UID key is the same "
              "on every phone\n");
    *(const struct seed **)((uint8_t *)a + AESF_SEEDS) = seeds;
    FIELD(a, AESF_NSEEDS_SR) = NSEEDS;
    FIELD(a, AESF_NSEEDS) = NSEEDS;
    FIELD(a, AESF_FAST_MAX) = AES_MAX_REQUEST;
    FIELD(a, AESF_ALIGN) = 1;
    /* Before it registers: matching on IOFunctionParent sees the whole set. */
    smp_publish(a);
    /* IOAESAccelerator::start: derives the seed keys through this class,
     * then publishes /dev/aes_0 and registers the service. */
    int ok = ((int (*)(void *, void *))VT_SLOTS(IOAESAccelerator_vtable)[VT_START])(a, provider);
    IOLog(ok ? "MSMSoftAES: registered (/dev/aes_0)\n" : "MSMSoftAES: IOAESAccelerator::start failed\n");
    if (ok) {
        void *th;
        os_retain(a);
        if (kernel_thread_start(match_watch, a, &th) == 0)
            thread_deallocate(th);
        else
            os_release(a);
    }
    return ok;
}

/* ---- class plumbing ---- */

static struct { vfn *vptr; uint32_t fields[5]; } sa_meta;
static vfn sa_meta_vt[VT_META_SLOTS];

/* This service is also the CPU nodes' platform-function parent (kmod.c,
 * smp_publish); everything else goes to IOService's own. */
static vfn sa_base_cpf;
static IOReturn sa_callPlatformFunction(void *a, const void *sym, int wait, void *p1, void *p2, void *p3, void *p4)
{
    IOReturn r;
    if (smp_platform_function(sym, p1, p2, &r))
        return r;
    return ((IOReturn(*)(void *, const void *, int, void *, void *, void *, void *))sa_base_cpf)(a, sym, wait, p1, p2,
                                                                                               p3, p4);
}
static vfn *sa_vt;   /* VT_AES_SLOTS slots, kmod_vt_alloc */

static const void *sa_getMetaClass(const void *self) { return &sa_meta; }

static void base_d1(struct softaes *a)
{
    ((void *(*)(void *))VT_SLOTS(IOAESAccelerator_vtable)[VT_D1])(a);
}

static struct softaes *sa_d1(struct softaes *a)
{
    base_d1(a);
    return a;
}

static void sa_d0(struct softaes *a)
{
    base_d1(a);
    OSObject_delete(a, sizeof(*a));
}

static void sa_free(struct softaes *a)
{
    wipe(a->uid, sizeof(a->uid));
    if (a->buf)
        IOFree(a->buf, BUF_BYTES);
    ((void (*)(void *))VT_SLOTS(IOAESAccelerator_vtable)[VT_FREE])(a);
}

static void *sa_alloc(const void *meta)
{
    struct softaes *a = OSObject_new(sizeof(*a));
    if (!a)
        return 0;
    bzero(a, sizeof(*a));
    IOAESAccelerator_ctor(a, &sa_meta);
    a->vptr = sa_vt;
    OSMetaClass_instanceConstructed(&sa_meta);
    return a;
}

void aes_meta_init(void)
{
    aes_init(kmod_alloc(AES_TABLE_WORDS * sizeof(uint32_t)));
    vfn *base = VT_SLOTS(IOAESAccelerator_vtable);
    sa_vt = kmod_vt_alloc(VT_AES_SLOTS);
    for (int i = 0; i < VT_AES_SLOTS; i++)
        sa_vt[i] = base[i];
    sa_vt[VT_D1] = (vfn)sa_d1;
    sa_vt[VT_D0] = (vfn)sa_d0;
    sa_vt[VT_GETMETACLASS] = (vfn)sa_getMetaClass;
    sa_vt[VT_FREE] = (vfn)sa_free;
    sa_vt[VT_START] = (vfn)sa_start;
    sa_vt[VT_AES_QUANTUM] = (vfn)sa_quantum;
    sa_vt[VT_AES_FAST] = (vfn)sa_fast;
    sa_vt[VT_AES_HAS_KEY] = (vfn)sa_has_key;
    sa_base_cpf = sa_vt[VT_CALLPLATFORMFUNCTION];
    sa_vt[VT_CALLPLATFORMFUNCTION] = (vfn)sa_callPlatformFunction;

    vfn *mvt = VT_SLOTS(OSMetaClass_vtable);
    for (int i = 0; i < VT_META_SLOTS; i++)
        sa_meta_vt[i] = mvt[i];
    sa_meta_vt[VT_META_ALLOC] = (vfn)sa_alloc;
    OSMetaClass_ctor(&sa_meta, "MSMSoftAES", IOAESAccelerator_gMetaClass, sizeof(struct softaes));
    sa_meta.vptr = sa_meta_vt;
}

void aes_meta_fini(void)
{
    OSMetaClass_dtor(&sa_meta);
}
