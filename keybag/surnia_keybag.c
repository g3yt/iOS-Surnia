/*
 * surnia_keybag: puts a system key bag into AppleKeyStore at every boot.
 *
 * Every AppleKeyStore call that asks about the device (lock state, unlock,
 * class keys) sleeps in the user client's command gate until a system bag
 * has been set (the key store's ready flag, +0xb8; selector 17 at
 * 0x80b2f310 waits in 0x80b2ec3c). securityd makes such a call at start,
 * and lockdownd, backboardd and SpringBoard wait on securityd
 * (docs/MILESTONE-2.md, run 60). On an iPhone, keybagd sets the bag at boot
 * from /private/var/keybags/systembag.kb, which the restore created; that
 * file's outer layer is encrypted with a key kept in effaceable storage,
 * which surnia does not have (keybagd decrypts it itself, with
 * CommonCrypto, and stops the boot when it cannot). So this program does
 * keybagd's boot-time part with the bag the kernel itself produces, whose
 * class keys AppleKeyStore wraps with the UID key (here MSMSoftAES's
 * stand-in, the same on every boot of one phone):
 *
 *   saved bag present: load it (selector 6) and set it as the system bag
 *                      (selector 5);
 *   none, or it does not load: create a bag with no passcode (selector 2,
 *                      what MKBKeyBagCreateSystem asks for), copy it out
 *                      (selector 3), set it, and save the copy, so the next
 *                      boot gets the same class keys back.
 *
 * Selectors and their arguments are MobileKeyBag's (10B329 shared cache:
 * 0x355385b0 create, 0x35538208 copy, 0x35538628 load, 0x35538370 set)
 * and AppleKeyStore's user client (0x80b2eec6 dispatch). None of these four
 * waits for the ready flag, so this works while securityd is blocked; the
 * set wakes it (0x80b2f1c0).
 *
 * Built against text stubs (the .tbd files beside this one) by the Mac's own clang and ld,
 * for iOS 6 armv7: a dyld-loaded Mach-O, unlike surniamon, because
 * IOKit's user-client calls are MIG messages best left to IOKit.framework.
 */
#include <stddef.h>
#include <stdint.h>

typedef uint32_t mach_port_t;
typedef int kern_return_t;
typedef void *CFMutableDictionaryRef;

extern mach_port_t mach_task_self_;
CFMutableDictionaryRef IOServiceMatching(const char *name);
mach_port_t IOServiceGetMatchingService(mach_port_t master, CFMutableDictionaryRef matching);
kern_return_t IOServiceOpen(mach_port_t service, mach_port_t task, uint32_t type, mach_port_t *conn);
kern_return_t IOServiceClose(mach_port_t conn);
kern_return_t IOObjectRelease(mach_port_t o);
kern_return_t IOConnectCallMethod(mach_port_t conn, uint32_t selector, const uint64_t *in, uint32_t in_cnt,
                                  const void *in_struct, size_t in_struct_cnt, uint64_t *out, uint32_t *out_cnt,
                                  void *out_struct, size_t *out_struct_cnt);

int open(const char *path, int flags, ...);
long read(int fd, void *buf, size_t n);
long write(int fd, const void *buf, size_t n);
int close(int fd);
int fsync(int fd);
int mkdir(const char *path, unsigned short mode);
int rename(const char *from, const char *to);
int unlink(const char *path);
int snprintf(char *buf, size_t n, const char *fmt, ...);
void exit(int status) __attribute__((noreturn));

#define O_RDONLY 0x0000
#define O_WRONLY 0x0001
#define O_CREAT 0x0200
#define O_TRUNC 0x0400

enum {
    SEL_CREATE = 2,    /* in: flags (0: system bag), passcode bytes; out: handle */
    SEL_COPY = 3,      /* in: handle; out: the bag's bytes */
    SEL_SET_SYSTEM = 5, /* in: handle */
    SEL_LOAD = 6,      /* in: the bag's bytes; out: handle */
};

#define DIR_KEYBAGS "/private/var/keybags"
#define SAVED DIR_KEYBAGS "/surnia-systembag.raw"
#define SAVED_TMP SAVED ".new"
#define SAVED_BAD SAVED ".bad"
#define BAG_MAX 0x8000u   /* MobileKeyBag's copy buffer */

static uint8_t bag[BAG_MAX];

static void say(const char *fmt, long a, long b)
{
    char line[160];
    int n = snprintf(line, sizeof(line), fmt, a, b);
    if (n > 0)
        write(2, line, (size_t)n < sizeof(line) ? (size_t)n : sizeof(line) - 1);
}

/* The saved bag, or 0 bytes if there is none (or it is unreadable). */
static size_t read_saved(void)
{
    int fd = open(SAVED, O_RDONLY);
    if (fd < 0)
        return 0;
    size_t n = 0;
    for (long r; n < BAG_MAX && (r = read(fd, bag + n, BAG_MAX - n)) > 0;)
        n += (size_t)r;
    close(fd);
    return n < BAG_MAX ? n : 0;
}

/* Written beside, synced, then renamed over: never half a bag on disk. */
static int save(size_t n)
{
    mkdir(DIR_KEYBAGS, 0700);
    int fd = open(SAVED_TMP, O_WRONLY | O_CREAT | O_TRUNC, 0600);
    if (fd < 0)
        return -1;
    int ok = write(fd, bag, n) == (long)n && fsync(fd) == 0;
    close(fd);
    if (!ok || rename(SAVED_TMP, SAVED) != 0) {
        unlink(SAVED_TMP);
        return -1;
    }
    return 0;
}

static kern_return_t set_system(mach_port_t c, uint64_t handle)
{
    return IOConnectCallMethod(c, SEL_SET_SYSTEM, &handle, 1, 0, 0, 0, 0, 0, 0);
}

int main(void)
{
    mach_port_t svc = IOServiceGetMatchingService(0, IOServiceMatching("AppleKeyStore"));
    mach_port_t c = 0;
    kern_return_t kr = svc ? IOServiceOpen(svc, mach_task_self_, 0, &c) : -1;
    if (svc)
        IOObjectRelease(svc);
    if (kr) {
        say("surnia_keybag: cannot open AppleKeyStore (%lx)\n", kr, 0);
        exit(1);
    }

    size_t n = read_saved();
    if (n) {
        uint64_t h = 0;
        uint32_t hn = 1;
        kr = IOConnectCallMethod(c, SEL_LOAD, 0, 0, bag, n, &h, &hn, 0, 0);
        if (!kr)
            kr = set_system(c, h);
        if (!kr) {
            say("surnia_keybag: system bag loaded (%ld bytes, handle %ld)\n", (long)n, (long)h);
            IOServiceClose(c);
            exit(0);
        }
        /* Kept for a look, not reused: a new bag replaces it below. */
        say("surnia_keybag: saved bag did not load (%lx); making a new one\n", kr, 0);
        rename(SAVED, SAVED_BAD);
    }

    uint64_t flags = 0, h = 0;
    uint32_t hn = 1;
    kr = IOConnectCallMethod(c, SEL_CREATE, &flags, 1, 0, 0, &h, &hn, 0, 0);
    if (kr) {
        say("surnia_keybag: cannot create the system bag (%lx)\n", kr, 0);
        IOServiceClose(c);
        exit(1);
    }
    /* Copied out before it is set: setting makes it the system bag and its
     * handle stops naming it (copy after set: e00002f0, not found, run 61).
     * MobileKeyBag's MKBKeyBagCreateSystem saves before it sets, too. */
    uint64_t in = h;
    size_t len = BAG_MAX;
    kern_return_t ckr = IOConnectCallMethod(c, SEL_COPY, &in, 1, 0, 0, 0, 0, bag, &len);
    kr = set_system(c, h);
    if (kr) {
        say("surnia_keybag: cannot set the system bag (%lx)\n", kr, 0);
        IOServiceClose(c);
        exit(1);
    }
    if (ckr || !len || len >= BAG_MAX || save(len))
        say("surnia_keybag: new system bag set, but not saved (%lx): next boot makes another\n", ckr, 0);
    else
        say("surnia_keybag: new system bag set and saved (%ld bytes)\n", (long)len, 0);
    IOServiceClose(c);
    exit(0);
}
