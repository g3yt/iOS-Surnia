/*
 * surniamon: a live picture of iOS userspace on surnia's screen.
 *
 * There is no UART, and the warm-reset post-mortem cannot see what an idle
 * system keeps in its caches (runs 49-51), so this runs inside iOS: launchd
 * starts it at load (org.surnia.mon), its stdout is /dev/console, which the
 * kernel's verbose console draws. Each round it prints, a page at a time with
 * a pause so a video catches every page:
 *
 *   1. every process (proc_info): pid, name, threads, CPU time and CPU since
 *      the last round, new ones marked, vanished ones listed;
 *   2. every thread of the processes the Lock Screen needs (backboardd,
 *      SpringBoard), and of any process that used CPU since the last round,
 *      from one stackshot (stack_snapshot): state, priority, what the kernel
 *      waits in, and the user call chain, named from the dyld shared cache
 *      and the kernel's symbols;
 *   3. crash reports that appeared (ReportCrash's directories).
 *
 * A static Mach-O with its own system call gates (sys.S): no dyld, no
 * libSystem. Runs as root (stack_snapshot needs it). Needs the kernel to run
 * unsigned code: boot-args amfi_get_out_of_my_way=1 cs_enforcement_disable=1
 * with /chosen/debug-enabled set (the shim sets it).
 */
#include <stdarg.h>
#include <stdint.h>

#include "lib.h"
#include "snap.h"
#include "sym.h"
#include "sys.h"

#define CACHE_PATH "/System/Library/Caches/com.apple.dyld/dyld_shared_cache_armv7"
#define KSYMS_PATH "/usr/share/surniamon/kernel.syms"
#define COLS 66
#define PAGE_PAUSE_MS 6000

/* ---- output ---- */

static int out_fd = 1;

/* A copy of every page on the card (run 67: iOS ran but drew nothing, and
 * the post-mortem cannot show these pages): MON_PATH, the boot before's
 * kept as MON_PREV. Opened by mon_main; -1 until then or if it cannot be. */
#define MON_PATH "/private/var/surnia-mon.txt"
#define MON_PREV "/private/var/surnia-mon.prev.txt"
static int copy_fd = -1;

static void out_raw(const char *s, uint32_t n)
{
    if (copy_fd >= 0)
        sys_write(copy_fd, s, n);
    if (sys_write(out_fd, s, n) < 0 && out_fd == 1) {
        long fd = sys_open("/dev/console", IOS_O_WRONLY | IOS_O_NOCTTY);
        if (fd >= 0) {
            out_fd = (int)fd;
            sys_write(out_fd, s, n);
        }
    }
}

static void say(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static void say(const char *fmt, ...)
{
    char line[256];
    va_list ap;
    va_start(ap, fmt);
    int n = k_vsnprintf(line, sizeof(line), fmt, ap);
    va_end(ap);
    if (n < 0)
        return;
    if ((uint32_t)n >= sizeof(line))
        n = sizeof(line) - 1;
    out_raw(line, (uint32_t)n);
}

/* ---- the kernel log, kept on the card ----
 *
 * The post-mortem shows only the last screen of the recovered kernel log, and
 * drivers log at the start of boot (run 65: no msmts line could be read).
 * So the kernel's message buffer (proc_info PROC_INFO_CALL_KERNMSGBUF, what
 * dmesg reads; root only) goes to KMSG_PATH on the root file system, the SD
 * card: each save appends only the text that is new since the last one, so
 * lines the ring has since overwritten stay in the file. The file from the
 * boot before is kept as KMSG_PREV. fsync after each save: the boot usually
 * ends in a warm reset. */
#define KMSG_PATH "/private/var/surnia-kmsg.txt"
#define KMSG_PREV "/private/var/surnia-kmsg.prev.txt"
#define KMSG_SIZE (256u << 10)
#define KMSG_TAIL 96u /* bytes of the last save looked for in the next one */
#define PROC_INFO_CALL_KERNMSGBUF 4

static char kmsg[KMSG_SIZE];
static char kmsg_tail[KMSG_TAIL];
static uint32_t kmsg_tail_len;
static int asked; /* Volume Down was pressed: a round now (what is everything stuck on?) */
static int kmsg_fd = -2; /* -2: not opened yet, -1: cannot be written */

static void kmsg_append(const char *s, uint32_t n)
{
    while (n) {
        long w = sys_write(kmsg_fd, s, n);
        if (w <= 0)
            return;
        s += w;
        n -= (uint32_t)w;
    }
}

static void kmsg_save(void)
{
    if (kmsg_fd == -2) {
        sys_rename(KMSG_PATH, KMSG_PREV);
        long fd = sys_open_mode(KMSG_PATH, IOS_O_WRONLY | IOS_O_CREAT | IOS_O_TRUNC | IOS_O_APPEND, 0644);
        kmsg_fd = fd < 0 ? -1 : (int)fd;
        if (fd < 0)
            say("mon: cannot create %s: errno %ld\n", KMSG_PATH, -fd);
    }
    if (kmsg_fd < 0)
        return;
    long n = sys_proc_info(PROC_INFO_CALL_KERNMSGBUF, 0, 0, 0, kmsg, KMSG_SIZE);
    if (n <= 0) {
        static int told;
        if (!told++)
            say("mon: kernel log: proc_info failed: errno %ld\n", -n);
        return;
    }
    uint32_t len = (uint32_t)n, from = 0;
    while (len && kmsg[len - 1] == 0)
        len--;
    if (kmsg_tail_len) {
        /* The last occurrence of the previous save's tail: what follows it is new. */
        uint32_t i = len >= kmsg_tail_len ? len - kmsg_tail_len + 1 : 0;
        int found = 0;
        while (i-- > 0)
            if (k_memcmp(kmsg + i, kmsg_tail, kmsg_tail_len) == 0) {
                from = i + kmsg_tail_len;
                found = 1;
                break;
            }
        if (!found) {
            static const char gap[] = "\n[surniamon: the kernel log wrapped since the last save; some lines lost]\n";
            kmsg_append(gap, sizeof(gap) - 1);
        }
    }
    static const char voldn[] = "msmts: buttons 00 -> 02";
    for (uint32_t i = from; kmsg_tail_len && i + sizeof(voldn) - 1 <= len; i++)
        if (kmsg[i] == 'm' && k_memcmp(kmsg + i, voldn, sizeof(voldn) - 1) == 0)
            asked = 1;
    if (from < len) {
        kmsg_append(kmsg + from, len - from);
        sys_fsync(kmsg_fd);
    }
    if (copy_fd >= 0)
        sys_fsync(copy_fd);
    kmsg_tail_len = len < KMSG_TAIL ? len : KMSG_TAIL;
    k_memcpy(kmsg_tail, kmsg + len - kmsg_tail_len, kmsg_tail_len);
}

/* Sleep, saving the kernel log every 3 s meanwhile. */
static void sleep_saving(uint32_t ms)
{
    for (;;) {
        kmsg_save();
        if (asked == 1 && ms > 3000)
            return;     /* the wait between rounds is over */
        uint32_t step = ms < 3000 ? ms : 3000;
        if (!step)
            return;
        sys_sleep_ms(step);
        ms -= step;
    }
}

/* ---- time ---- */

static uint32_t boot_sec;
static uint64_t tb_hz = 19200000; /* MSM8916's generic timer, unless hw.tbfrequency says otherwise */

static uint32_t uptime(void)
{
    uint32_t tv[2] = { 0, 0 };
    sys_gettimeofday(tv);
    return tv[0] - boot_sec;
}

static long sysctl_name(const char *name, void *out, uint32_t len)
{
    int mib[2] = { 0, 3 }, oid[12];
    uint32_t oidlen = sizeof(oid);
    long r = sys_sysctl(mib, 2, oid, &oidlen, name, k_strlen(name));
    if (r < 0)
        return r;
    uint32_t l = len;
    r = sys_sysctl(oid, oidlen / 4, out, &l, 0, 0);
    return r < 0 ? r : (long)l;
}

static uint32_t ticks_to_tenths(uint64_t ticks)
{
    uint64_t per = tb_hz / 10;
    return (uint32_t)(ticks / (per ? per : 1));
}

/* Tenths of a second, "12.3". */
static void fmt_tenths(char *buf, uint32_t size, uint64_t tenths)
{
    k_snprintf(buf, size, "%u.%u", (unsigned)(tenths / 10), (unsigned)(tenths % 10));
}

/* ---- symbols ---- */

static struct dsc cache;
static int cache_ok;
static struct dsc_image cache_img[1024];
static struct ksyms ksyms;
static struct ksym ksym_tab[8192];

static const uint8_t *map_file(const char *path, uint32_t *size)
{
    long fd = sys_open(path, IOS_O_RDONLY);
    if (fd < 0)
        return 0;
    long n = sys_lseek_end((int)fd);
    long p = n > 0 ? sys_mmap((uint32_t)n, IOS_PROT_READ, IOS_MAP_PRIVATE, (int)fd) : -1;
    sys_close((int)fd);
    if (p < 0 && p > -4096)
        return 0;
    *size = (uint32_t)n;
    return (const uint8_t *)p;
}

static void load_symbols(void)
{
    uint32_t size = 0;
    const uint8_t *m = map_file(CACHE_PATH, &size);
    if (!m) {
        say("mon: cannot map the shared cache: user frames stay hex\n");
    } else {
        int r = dsc_init(&cache, m, size, cache_img, sizeof(cache_img) / sizeof(cache_img[0]));
        uint64_t start = 0;
        long s = sys_shared_region_check_np(&start);
        if (r < 0) {
            say("mon: shared cache: bad header (%d)\n", r);
        } else if (s < 0 || !start) {
            say("mon: no shared region yet (%ld): slide unknown\n", s);
        } else {
            cache.slide = (uint32_t)start - dsc_base(&cache);
            cache_ok = 1;
            say("mon: shared cache %uM, %u images, slide %x, %s local symbols\n", (unsigned)(size >> 20),
                (unsigned)cache.nimg, (unsigned)cache.slide, cache.ls ? "with" : "no");
        }
    }
    m = map_file(KSYMS_PATH, &size);
    if (m)
        ks_init(&ksyms, (const char *)m, size, ksym_tab, sizeof(ksym_tab) / sizeof(ksym_tab[0]));
    say("mon: %u kernel symbols\n", (unsigned)ksyms.n);
}

/* Kernel address: "name+off" within 4 KiB of an exported symbol, else hex.
 * Only exported symbols are known, so a far "name+5804" (run 52) named the
 * wrong function. */
static void kname(uint32_t a, char *out, uint32_t len)
{
    if (!a)
        k_snprintf(out, len, "-");
    else if (ks_symbolize(&ksyms, a, 0x1000, out, len) < 0)
        k_snprintf(out, len, "%x", (unsigned)a);
}

/* User address of a task: shared cache name, "exe+off" from its load list,
 * or hex. Short: shared cache names without their offset. */
static void uname_(const struct ss_task *t, uint32_t a, char *out, uint32_t len, int short_)
{
    if (cache_ok && dsc_symbolize(&cache, a, out, len) == 0) {
        for (char *c = out; short_ && *c; c++)
            if (*c == '+' && c != out) {
                *c = 0;
                break;
            }
        return;
    }
    uint32_t best = 0, lowest = 0xffffffffu;
    int found = 0, idx = 0;
    for (uint32_t i = 0; i < t->nload; i++) {
        const uint8_t *e = t->load + i * SS_LOADINFO_SIZE;
        uint32_t la = ld_le32(e);
        if (la < lowest)
            lowest = la;
        if (la <= a && (!found || la > best))
            best = la, found = 1, idx = (int)i;
    }
    if (found && a - best < 0x01000000) {
        /* dyld's uuid list holds dyld itself (high, near 0x2fe00000) and the
         * images outside the shared cache; the main executable loads lowest. */
        if (best == lowest)
            k_snprintf(out, len, "%s+%x", t->comm, (unsigned)(a - best));
        else
            k_snprintf(out, len, "img%d+%x", idx, (unsigned)(a - best));
    } else {
        k_snprintf(out, len, "%x", (unsigned)a);
    }
}

/* ---- processes (proc_info) ---- */

#define MAXPROC 400
#define PROC_ALL_PIDS 1
#define PROC_PIDTASKINFO 4
#define PROC_PIDTBSDINFO 3
#define PROC_INFO_LISTPIDS 1
#define PROC_INFO_PIDINFO 2
#define BSDINFO_SIZE 136
#define TASKINFO_SIZE 96

struct pinfo {
    int32_t pid, ppid;
    uint32_t start;          /* seconds since boot */
    uint32_t status;
    uint32_t threads, running;
    uint64_t cpu_ticks;      /* user + system, mach absolute time units (not ns on ARM) */
    uint32_t rss_kb;
    uint32_t delta_tenths;   /* CPU since the last round */
    int is_new;
    char name[33];
};

static struct pinfo procs[MAXPROC], prev[MAXPROC];
static uint32_t nprocs, nprev;
static int32_t pidbuf[1024];
static int round_no;

static const struct pinfo *find_prev(int32_t pid, uint32_t start)
{
    for (uint32_t i = 0; i < nprev; i++)
        if (prev[i].pid == pid && prev[i].start == start)
            return &prev[i];
    return 0;
}

static void read_procs(void)
{
    nprocs = 0;
    long n = sys_proc_info(PROC_INFO_LISTPIDS, PROC_ALL_PIDS, 0, 0, pidbuf, sizeof(pidbuf));
    if (n < 0) {
        say("mon: proc_info(listpids) failed: errno %ld\n", -n);
        return;
    }
    uint32_t count = (uint32_t)n / 4;
    if (count > sizeof(pidbuf) / 4)
        count = sizeof(pidbuf) / 4;
    uint8_t b[256], t[256];
    for (uint32_t i = 0; i < count && nprocs < MAXPROC; i++) {
        int32_t pid = pidbuf[i];
        if (pid < 0)
            continue;
        long rb = sys_proc_info(PROC_INFO_PIDINFO, pid, PROC_PIDTBSDINFO, 0, b, sizeof(b));
        if (rb != BSDINFO_SIZE)
            continue;
        struct pinfo *p = &procs[nprocs++];
        k_memset(p, 0, sizeof(*p));
        p->pid = pid;
        p->status = ld_le32(b + 4);
        p->ppid = (int32_t)ld_le32(b + 16);
        const char *nm = (const char *)b + 64;
        if (!nm[0])
            nm = (const char *)b + 48;
        for (int k = 0; k < 32 && nm[k]; k++)
            p->name[k] = nm[k];
        p->start = ld_le32(b + 120) - boot_sec;
        long rt = sys_proc_info(PROC_INFO_PIDINFO, pid, PROC_PIDTASKINFO, 0, t, sizeof(t));
        if (rt == TASKINFO_SIZE) {
            uint64_t user = (uint64_t)ld_le32(t + 16) | ((uint64_t)ld_le32(t + 20) << 32);
            uint64_t sys = (uint64_t)ld_le32(t + 24) | ((uint64_t)ld_le32(t + 28) << 32);
            p->cpu_ticks = user + sys;
            p->rss_kb = ld_le32(t + 8) >> 10;
            p->threads = ld_le32(t + 84);
            p->running = ld_le32(t + 88);
        }
        const struct pinfo *q = find_prev(pid, p->start);
        p->is_new = round_no > 1 && !q;
        uint64_t before = q ? q->cpu_ticks : 0;
        p->delta_tenths = p->cpu_ticks > before ? ticks_to_tenths(p->cpu_ticks - before) : 0;
    }
    /* By pid (the kernel lists the newest first). */
    for (uint32_t i = 1; i < nprocs; i++) {
        struct pinfo t = procs[i];
        uint32_t j = i;
        while (j > 0 && procs[j - 1].pid > t.pid) {
            procs[j] = procs[j - 1];
            j--;
        }
        procs[j] = t;
    }
}

static void print_procs(void)
{
    uint32_t running = 0;
    for (uint32_t i = 0; i < nprocs; i++)
        running += procs[i].running;
    /* Cores the kernel has, and how many it runs on (2 once core 1 joins: shim smp_kernel=1). */
    int ncpu = 0, active = 0;
    sysctl_name("hw.ncpu", &ncpu, sizeof(ncpu));
    sysctl_name("hw.activecpu", &active, sizeof(active));
    say("=== mon round %d, up %us: %u processes, %u threads running ===\n", round_no, (unsigned)uptime(),
        (unsigned)nprocs, (unsigned)running);
    say("cpus %d, active %d\n", ncpu, active);
    char line[COLS + 8];
    uint32_t hl = 0;
    for (int h = 0; h < 2; h++)
        hl += (uint32_t)k_snprintf(line + hl, sizeof(line) - hl, "%s%5s %-11s%3s%6s%5s", h ? "|" : "", "pid", "name",
                                   "thr", "cpu", "+cpu");
    say("%s\n", line);
    for (uint32_t i = 0; i < nprocs; i += 2) {
        uint32_t len = 0;
        for (uint32_t j = i; j < i + 2 && j < nprocs; j++) {
            const struct pinfo *p = &procs[j];
            char cpu[12], d[12];
            fmt_tenths(cpu, sizeof(cpu), ticks_to_tenths(p->cpu_ticks));
            fmt_tenths(d, sizeof(d), p->delta_tenths);
            /* N new since the last round, R threads running, Z zombie */
            char mark = p->is_new ? 'N' : p->status == 5 ? 'Z' : p->running ? 'R' : ' ';
            len += (uint32_t)k_snprintf(line + len, sizeof(line) - len, "%s%5d%c%-11.11s%3u%6s%5s",
                                        j == i ? "" : "|", (int)p->pid, mark, p->name, (unsigned)p->threads, cpu,
                                        p->delta_tenths ? d : "");
        }
        say("%s\n", line);
    }
    /* Processes that are gone since the last round (exited, crashed, killed). */
    char gone[COLS + 8];
    uint32_t glen = 0, ngone = 0;
    for (uint32_t i = 0; i < nprev; i++) {
        int alive = 0;
        for (uint32_t j = 0; j < nprocs && !alive; j++)
            alive = procs[j].pid == prev[i].pid && procs[j].start == prev[i].start;
        if (alive)
            continue;
        if (ngone++ == 0)
            glen = (uint32_t)k_snprintf(gone, sizeof(gone), "gone:");
        if (glen > COLS - 20) {
            say("%s\n", gone);
            glen = (uint32_t)k_snprintf(gone, sizeof(gone), "     ");
        }
        glen += (uint32_t)k_snprintf(gone + glen, sizeof(gone) - glen, " %s(%d)", prev[i].name, (int)prev[i].pid);
    }
    if (ngone)
        say("%s\n", gone);
}

/* ---- threads (stackshot) ---- */

#define SNAP_MAX (4u << 20)
static uint8_t snapbuf[SNAP_MAX];
static struct ss_task snap_tasks[512];
static struct ss_thread snap_threads[4096];
static struct ss_snapshot snap = { snap_tasks, 512, 0, snap_threads, 4096, 0, 0 };
static uint32_t snap_size = 512u << 10;

static int take_snapshot(void)
{
    for (;;) {
        long n = sys_stack_snapshot(-1, snapbuf, snap_size, SS_SAVE_LOADINFO);
        if (n == -28 && snap_size < SNAP_MAX) { /* ENOSPC */
            snap_size *= 2;
            continue;
        }
        if (n == -2) {
            /* stack_snapshot2 found nothing traced after its debugger trap. */
            say("mon: stack_snapshot: the debugger trap took no snapshot (ENOENT)\n");
            return -1;
        }
        if (n < 0) {
            say("mon: stack_snapshot failed: errno %ld\n", -n);
            return -1;
        }
        int r = ss_parse(snapbuf, (uint32_t)n, &snap);
        if (r < 0)
            say("mon: stackshot: %u bytes, parse stopped at %u (%d); %u tasks, %u threads kept\n", (unsigned)n,
                (unsigned)snap.bad_offset, r, (unsigned)snap.ntasks, (unsigned)snap.nthreads);
        return 0;
    }
}

static const struct ss_task *snap_task(int32_t pid)
{
    for (uint32_t i = 0; i < snap.ntasks; i++)
        if (snap.tasks[i].pid == pid)
            return &snap.tasks[i];
    return 0;
}

static char state_char(int32_t st)
{
    if (st & TH_RUN)
        return 'R';
    if (st & TH_UNINT)
        return 'U';
    if (st & TH_SUSP)
        return 'S';
    if (st & TH_WAIT)
        return 'W';
    return '?';
}

/* Frame i of a thread's user chain, named. Pairs are (pc, sp), (lr, r7),
 * then ([r7+4], [r7]) up the chain; return addresses are looked up 2 bytes
 * back, inside the call. 0 when the chain ends. */
static int frame_name(const struct ss_task *t, const struct ss_thread *th, uint32_t i, char *nm, uint32_t len,
                      int short_)
{
    if (i >= th->nuser)
        return 0;
    uint32_t pc = ss_frame_pc(th->uframes, i);
    if (!pc)
        return 0;
    uname_(t, i == 0 ? pc : pc - 2, nm, len, short_);
    return 1;
}

static int starts(const char *s, const char *p)
{
    return k_strncmp(s, p, k_strlen(p)) == 0;
}

/* "first a < b < c", continued on lines starting with cont, wrapped at COLS,
 * at most max_lines lines. short_: names without offsets, and a leading
 * mach_msg_trap folded into its mach_msg. */
static void print_chain2(const char *first, const char *cont, const struct ss_task *t, const struct ss_thread *th,
                         uint32_t max_frames, int max_lines, int short_)
{
    char line[COLS + 48];
    uint32_t start = (uint32_t)k_snprintf(line, sizeof(line), "%s", first), len = start;
    int lines = 0;
    char nm[40];
    for (uint32_t i = 0; i < max_frames && frame_name(t, th, i, nm, sizeof(nm), short_); i++) {
        if (short_ && i == 0 && starts(nm, "mach_msg_trap"))
            continue;
        uint32_t w = k_strlen(nm) + (len > start ? 3 : 0);
        if (len + w > COLS && len > start) {
            say("%s\n", line);
            if (++lines >= max_lines)
                return;
            start = len = (uint32_t)k_snprintf(line, sizeof(line), "%s", cont);
        }
        len += (uint32_t)k_snprintf(line + len, sizeof(line) - len, "%s%s", len > start ? " < " : "", nm);
    }
    if (len > start)
        say("%s\n", line);
}

static void print_chain(const struct ss_task *t, const struct ss_thread *th, uint32_t max_frames, int max_lines)
{
    print_chain2("    ", "    ", t, th, max_frames, max_lines, 0);
}

/* One page: where every process's first thread is. Those idle in a run loop
 * (__CFRunLoopServiceMachPort in their top frames) or in dispatch's worker
 * wait (the main thread gone, dispatch_main) share a line each. */
static void print_main_threads(void)
{
    say("=== main threads, round %d, up %us ===\n", round_no, (unsigned)uptime());
    char idle[2][COLS + 24];
    uint32_t ilen[2] = { 0, 0 };
    static const char *const idle_tag[2] = { "idle in run loop:", "only dispatch threads:" };
    for (uint32_t k = 0; k < snap.ntasks; k++) {
        const struct ss_task *t = &snap.tasks[k];
        if (t->pid == 0 || t->pid == sys_getpid() || !t->nthreads)
            continue;
        const struct ss_thread *th = &snap.threads[t->first_thread];
        int kind = -1;
        char nm[40];
        for (uint32_t i = 0; i < 8 && frame_name(t, th, i, nm, sizeof(nm), 1); i++) {
            if (starts(nm, "__CFRunLoopServiceMachPort"))
                kind = 0;
            else if (i < 2 && (starts(nm, "__workq_kernreturn") || starts(nm, "_dispatch_mgr_invoke")))
                kind = 1;
        }
        if (kind >= 0) {
            char item[40];
            k_snprintf(item, sizeof(item), " %s", t->comm);
            uint32_t w = k_strlen(item);
            if (!ilen[kind])
                ilen[kind] = (uint32_t)k_snprintf(idle[kind], sizeof(idle[kind]), "%s", idle_tag[kind]);
            if (ilen[kind] + w > COLS) {
                say("%s\n", idle[kind]);
                ilen[kind] = (uint32_t)k_snprintf(idle[kind], sizeof(idle[kind]), "  ");
            }
            ilen[kind] += (uint32_t)k_snprintf(idle[kind] + ilen[kind], sizeof(idle[kind]) - ilen[kind], "%s", item);
            continue;
        }
        char first[32];
        k_snprintf(first, sizeof(first), "%5d %-11.11s %c ", (int)t->pid, t->comm, state_char(th->state));
        if (!th->nuser)
            k_snprintf(first + k_strlen(first), sizeof(first) - k_strlen(first), "(no user frames)");
        print_chain2(first, "                    ", t, th, 10, 2, 1);
    }
    for (int k = 0; k < 2; k++)
        if (ilen[k])
            say("%s\n", idle[k]);
}

/*
 * The rest of a thread's kernel chain, from frame `from`: for a thread stuck
 * uninterruptibly, the frames past the scheduler say which driver holds it
 * (kext addresses print in hex: look them up in the kernelcache).
 */
static void print_kchain(const struct ss_thread *th, uint32_t from)
{
    char line[COLS + 48], nm[40];
    uint32_t len = (uint32_t)k_snprintf(line, sizeof(line), "    k:");
    int lines = 0;
    for (uint32_t i = from; i < th->nkern && i < from + 16; i++) {
        kname(ss_frame_pc(th->kframes, i), nm, sizeof(nm));
        uint32_t w = k_strlen(nm) + 3;
        if (len + w > COLS && len > 6) {
            say("%s\n", line);
            if (++lines >= 3)
                return;
            len = (uint32_t)k_snprintf(line, sizeof(line), "      ");
        }
        len += (uint32_t)k_snprintf(line + len, sizeof(line) - len, "%s%s", len > 6 ? " < " : " ", nm);
    }
    if (len > 6)
        say("%s\n", line);
}

static void print_threads(const struct pinfo *p, const char *why)
{
    const struct ss_task *t = snap_task(p->pid);
    char cpu[12];
    fmt_tenths(cpu, sizeof(cpu), ticks_to_tenths(p->cpu_ticks));
    say("=== %s pid %d (%s): %u threads, cpu %ss, %uK ===\n", p->name, (int)p->pid, why,
        (unsigned)(t ? t->nthreads : p->threads), cpu, (unsigned)p->rss_kb);
    if (!t) {
        say("  (not in the stackshot)\n");
        return;
    }
    if (t->flags & SS_F_PID_SUSPENDED)
        say("  task suspended (%d)\n", (int)t->suspend_count);
    for (uint32_t i = 0; i < t->nthreads; i++) {
        const struct ss_thread *th = &snap.threads[t->first_thread + i];
        uint32_t tenths = ticks_to_tenths(th->user_time + th->system_time);
        char tc[12], k1[40], k2[40];
        fmt_tenths(tc, sizeof(tc), tenths);
        /* The kernel side: the continuation a blocked thread resumes in, or
         * the top of its kernel stack. */
        if (th->nkern) {
            kname(ss_frame_pc(th->kframes, 0), k1, sizeof(k1));
            if (th->nkern > 1)
                kname(ss_frame_pc(th->kframes, 1), k2, sizeof(k2));
            else
                k2[0] = 0;
        } else {
            kname((uint32_t)th->continuation, k1, sizeof(k1));
            k2[0] = 0;
        }
        say(" T%u %c p%d %ss k:%s%s%s\n", (unsigned)i + 1, state_char(th->state), (int)th->sched_pri, tc, k1,
            k2[0] ? " < " : "", k2);
        if ((th->state & TH_UNINT) && th->nkern > 2)
            print_kchain(th, 2);
        print_chain(t, th, i == 0 ? 14 : 7, i == 0 ? 3 : 1);
    }
}

/* ---- crash reports ---- */

static const struct {
    const char *path, *tag;
} crash_dirs[] = {
    { "/var/mobile/Library/Logs/CrashReporter", "mobile" },
    { "/Library/Logs/CrashReporter", "root" },
    { "/var/logs/CrashReporter", "logs" },
};

#define MAXSEEN 512
static char seen_names[MAXSEEN][48];
static uint32_t nseen;

/* 1 if dir/name was listed before (or the table is full), else records it. */
static int seen(uint32_t dir, const char *name)
{
    char key[48];
    k_snprintf(key, sizeof(key), "%u/%s", (unsigned)dir, name);
    for (uint32_t i = 0; i < nseen; i++)
        if (k_strcmp(seen_names[i], key) == 0)
            return 1;
    if (nseen == MAXSEEN)
        return 1;
    k_memcpy(seen_names[nseen++], key, sizeof(key));
    return 0;
}

struct crasher {
    char name[24];
    uint32_t total, fresh;
    int summarized;
    char path[160];          /* the first report seen, summarized once */
};
static struct crasher crashers[32];
static uint32_t ncrashers;

static struct crasher *crasher_for(const char *file)
{
    char name[24];
    uint32_t n = 0;
    while (file[n] && file[n] != '_' && n < sizeof(name) - 1)
        name[n] = file[n], n++;
    name[n] = 0;
    for (uint32_t i = 0; i < ncrashers; i++)
        if (k_strcmp(crashers[i].name, name) == 0)
            return &crashers[i];
    if (ncrashers == sizeof(crashers) / sizeof(crashers[0]))
        return 0;
    struct crasher *c = &crashers[ncrashers++];
    k_memset(c, 0, sizeof(*c));
    k_memcpy(c->name, name, sizeof(name));
    return c;
}

static uint8_t crashbuf[96 << 10];

static const uint8_t *find_text(const uint8_t *b, uint32_t n, const char *pat)
{
    uint32_t m = k_strlen(pat);
    for (uint32_t i = 0; i + m <= n; i++)
        if (b[i] == (uint8_t)pat[0] && k_memcmp(b + i, pat, m) == 0)
            return b + i;
    return 0;
}

/* The line at p, runs of spaces folded, cut at COLS - 2; returns the next line. */
static const uint8_t *say_line(const char *indent, const uint8_t *p, const uint8_t *end)
{
    char line[COLS + 8];
    uint32_t len = (uint32_t)k_snprintf(line, sizeof(line), "%s", indent);
    int space = 0;
    while (p < end && *p != '\n' && *p != '<') {
        if (*p == ' ' || *p == '\t') {
            space = 1;
        } else {
            if (space && len < COLS)
                line[len++] = ' ';
            space = 0;
            if (len < COLS)
                line[len++] = (char)*p;
        }
        p++;
    }
    line[len] = 0;
    say("%s\n", line);
    while (p < end && *p != '\n')
        p++;
    return p < end ? p + 1 : end;
}

/* What a crash report says: the exception, dyld's or the app's message, and
 * the top of the crashed thread. The text is a string in the report's plist. */
static void summarize_crash(const struct crasher *c)
{
    long fd = sys_open(c->path, IOS_O_RDONLY);
    if (fd < 0)
        return;
    long n = sys7(SYS_read, fd, (long)crashbuf, sizeof(crashbuf), 0, 0, 0, 0);
    sys_close((int)fd);
    if (n <= 0)
        return;
    const uint8_t *b = crashbuf, *end = crashbuf + n, *p;
    const char *file = c->path;
    for (const char *q = c->path; *q; q++)
        if (*q == '/')
            file = q + 1;
    say("--- %s crashed, first report:\n  %.62s\n", c->name, file);
    static const char *const one[] = { "Exception Type:", "Exception Codes:", "Crashed Thread:" };
    for (uint32_t i = 0; i < 3; i++)
        if ((p = find_text(b, (uint32_t)n, one[i])) != 0)
            say_line("  ", p, end);
    static const char *const two[] = { "Dyld Error Message:", "Application Specific Information:" };
    for (uint32_t i = 0; i < 2; i++)
        if ((p = find_text(b, (uint32_t)n, two[i])) != 0) {
            p = say_line("  ", p, end);
            for (int k = 0; k < 2 && p < end && *p != '\n'; k++)
                p = say_line("    ", p, end);
        }
    if ((p = find_text(b, (uint32_t)n, "Crashed Thread:")) != 0) {
        uint32_t t = 0;
        p += 15;
        while (p < end && *p == ' ')
            p++;
        while (p < end && *p >= '0' && *p <= '9')
            t = t * 10 + (uint32_t)(*p++ - '0');
        char pat[32];
        k_snprintf(pat, sizeof(pat), "Thread %u Crashed:", (unsigned)t);
        if ((p = find_text(b, (uint32_t)n, pat)) != 0) {
            p = say_line("  ", p, end);
            for (int k = 0; k < 6 && p < end && *p != '\n'; k++)
                p = say_line("    ", p, end);
        }
    }
}

static void list_crashes(void)
{
    uint8_t buf[4096];
    for (uint32_t i = 0; i < ncrashers; i++)
        crashers[i].fresh = 0;
    for (uint32_t d = 0; d < sizeof(crash_dirs) / sizeof(crash_dirs[0]); d++) {
        long fd = sys_open(crash_dirs[d].path, IOS_O_RDONLY);
        if (fd < 0)
            continue;
        long base = 0, n;
        while ((n = sys_getdirentries((int)fd, buf, sizeof(buf), &base)) > 0) {
            /* struct dirent: u32 d_ino, u16 d_reclen, u8 d_type, u8 d_namlen, char d_name[256] */
            for (long off = 0; off + 8 <= n;) {
                uint16_t reclen = (uint16_t)(buf[off + 4] | (buf[off + 5] << 8));
                uint8_t type = buf[off + 6], namlen = buf[off + 7];
                if (reclen < 8 || off + reclen > n)
                    break;
                char name[64];
                uint32_t k = 0;
                while (k < namlen && k < sizeof(name) - 1)
                    name[k] = (char)buf[off + 8 + k], k++;
                name[k] = 0;
                off += reclen;
                /* Reports only: not directories (Panics, Baseband, ...) nor
                 * LatestCrash* copies. DT_DIR = 4. */
                if (!ld_le32(buf + off - reclen) || type == 4 || name[0] == '.' || starts(name, "LatestCrash") ||
                    seen(d, name))
                    continue;
                struct crasher *c = crasher_for(name);
                if (!c)
                    continue;
                c->total++;
                c->fresh++;
                if (!c->path[0])
                    k_snprintf(c->path, sizeof(c->path), "%s/%s", crash_dirs[d].path, name);
            }
        }
        sys_close((int)fd);
    }
    char line[COLS + 24];
    uint32_t len = 0;
    for (uint32_t i = 0; i < ncrashers; i++) {
        const struct crasher *c = &crashers[i];
        if (!c->fresh)
            continue;
        char item[48];
        k_snprintf(item, sizeof(item), " %s %u(+%u)", c->name, (unsigned)c->total, (unsigned)c->fresh);
        if (!len)
            len = (uint32_t)k_snprintf(line, sizeof(line), "crash reports:");
        if (len + k_strlen(item) > COLS) {
            say("%s\n", line);
            len = (uint32_t)k_snprintf(line, sizeof(line), " ");
        }
        len += (uint32_t)k_snprintf(line + len, sizeof(line) - len, "%s", item);
    }
    if (len)
        say("%s\n", line);
    for (uint32_t i = 0; i < ncrashers; i++)
        if (!crashers[i].summarized && crashers[i].path[0]) {
            crashers[i].summarized = 1;
            summarize_crash(&crashers[i]);
        }
}

/* ---- rounds ---- */

/* ---- profile: where the CPU goes ----
 *
 * 5 s of whole-system stackshots, one every 20 ms. A thread counts in a
 * sample when it is running or used CPU since the previous sample (the
 * kernel's idle threads, pid 0, are left out). The key is its process, then
 * its top two user frames (short names), led by the top kernel frame when
 * it is in the kernel. Run C18: backboardd used half a core and its frames
 * waited 20-30 ms for the GPU, yet only 2-3% of its time was in the GL calls
 * the engine times; typing lagged too. Images outside the shared cache (the
 * GL engine with Mesa) print as imgN+offset; backboardd's load list follows,
 * to map N to a UUID.
 */
#define PROF_KEYS 128
static struct { char key[100]; uint32_t n; } prof[PROF_KEYS];
static uint32_t nprof;
#define PROF_TH 2048            /* open addressing on the thread id */
static struct { uint64_t tid, cpu; } prof_th[PROF_TH];

static void prof_add(const char *key)
{
    for (uint32_t i = 0; i < nprof; i++)
        if (k_strcmp(prof[i].key, key) == 0) {
            prof[i].n++;
            return;
        }
    if (nprof < PROF_KEYS) {
        k_snprintf(prof[nprof].key, sizeof(prof[nprof].key), "%s", key);
        prof[nprof++].n = 1;
    } else {
        prof[PROF_KEYS - 1].n++;     /* the last slot doubles as "other" */
    }
}

/* 1 when the thread used CPU since its last sample (0 the first time). */
static int prof_ran(const struct ss_thread *th)
{
    uint64_t cpu = th->user_time + th->system_time;
    uint32_t h = (uint32_t)(th->tid * 2654435761u) % PROF_TH;
    for (uint32_t k = 0; k < PROF_TH; k++, h = (h + 1) % PROF_TH) {
        if (prof_th[h].tid == th->tid) {
            int ran = cpu != prof_th[h].cpu;
            prof_th[h].cpu = cpu;
            return ran;
        }
        if (!prof_th[h].tid) {
            prof_th[h].tid = th->tid;
            prof_th[h].cpu = cpu;
            return 0;
        }
    }
    return 0;
}

static uint64_t now_ticks(void)
{
    uint32_t tv[2] = { 0, 0 };
    sys_gettimeofday(tv);
    return (uint64_t)tv[0] * 1000000u + tv[1];
}

/* Run C20: 250 whole-system stackshots in 5 s stalled the phone (each one
 * stops every CPU while it walks every thread). Now: backboardd alone, 25
 * shots 200 ms apart, given up when one takes over 10 ms. */
static void profile(void)
{
    nprof = 0;
    k_memset(prof_th, 0, sizeof(prof_th));
    int32_t bbd = -1;
    for (uint32_t i = 0; i < nprocs; i++)
        if (k_strcmp(procs[i].name, "backboardd") == 0)
            bbd = procs[i].pid;
    if (bbd < 0)
        return;
    uint32_t samples = 0, hits = 0, slowest = 0;
    for (uint32_t s_ = 0; s_ < 25; s_++) {
        uint64_t t0 = now_ticks();
        long n = sys_stack_snapshot(bbd, snapbuf, snap_size, SS_SAVE_LOADINFO);
        uint32_t us = (uint32_t)(now_ticks() - t0);
        if (us > slowest)
            slowest = us;
        if (us > 10000) {
            say("mon: profile stopped: a stackshot of backboardd took %u us\n", us);
            break;
        }
        if (n > 0 && ss_parse(snapbuf, (uint32_t)n, &snap) >= 0) {
            const struct ss_task *t = snap_task(bbd);
            if (t) {
                samples++;
                for (uint32_t i = 0; i < t->nthreads; i++) {
                    const struct ss_thread *th = &snap.threads[t->first_thread + i];
                    int ran = prof_ran(th);
                    if (!ran && !(th->state & TH_RUN))
                        continue;
                    char key[100], a[40], b[40], kk[40];
                    a[0] = b[0] = kk[0] = 0;
                    frame_name(t, th, 0, a, sizeof(a), 1);
                    frame_name(t, th, 1, b, sizeof(b), 1);
                    if (th->nkern)
                        kname(ss_frame_pc(th->kframes, 0), kk, sizeof(kk));
                    k_snprintf(key, sizeof(key), "T%u %s%s%s%s < %s", (unsigned)i + 1, kk[0] ? "k:" : "", kk,
                               kk[0] ? " | " : "", a, b);
                    prof_add(key);
                    hits++;
                }
            }
        }
        sys_sleep_ms(200);
    }
    if (hits < 10)
        return;                     /* idle: nothing worth a page */
    say("=== profile backboardd, up %us: %u samples 200 ms apart, %u thread hits, slowest shot %u us ===\n",
        (unsigned)uptime(), samples, hits, slowest);
    for (uint32_t shown = 0; shown < 20; shown++) {
        uint32_t best = 0;
        for (uint32_t i = 1; i < nprof; i++)
            if (prof[i].n > prof[best].n)
                best = i;
        if (!nprof || !prof[best].n)
            break;
        say("%3u%% %4u %s\n", (unsigned)(prof[best].n * 100u / hits), (unsigned)prof[best].n, prof[best].key);
        prof[best].n = 0;
    }
    const struct ss_task *t = snap_task(bbd);
    if (t) {
        say("  images:");
        for (uint32_t i = 0; i < t->nload && i < 12; i++) {
            const uint8_t *e = t->load + i * SS_LOADINFO_SIZE;
            say(" img%u %x %02x%02x%02x%02x", (unsigned)i, (unsigned)ld_le32(e), e[4], e[5], e[6], e[7]);
        }
        say("\n");
    }
}

/* SpringBoard waits on backboardd, which waits on lockdownd (run 52), which
 * waits on securityd, stuck in an AppleKeyStore call (runs 54-57). */
static const char *const watch[] = { "securityd", "backboardd", "SpringBoard" };

static int quick;   /* an asked-for round goes to the file; nobody reads the screen */

static void pause_page(void)
{
    sleep_saving(quick ? 300 : PAGE_PAUSE_MS);
}

/* Snapshots only when asked for by a file on the card: each one stops the other core, and
 * on 2026-12-27 one of 25 every 45 s took the phone down (docs/PANIC-LEVEL.md). */
#define SNAPS_ON "/private/var/surnia-snapshots"
static int snaps_on(void)
{
    long fd = sys_open(SNAPS_ON, 0);
    if (fd < 0)
        return 0;
    sys_close((int)fd);
    return 1;
}

static void do_round(void)
{
    round_no++;
    read_procs();
    print_procs();
    list_crashes();
    if (!snaps_on())
        goto done;
    if (take_snapshot() < 0) {
        pause_page();
        goto done;
    }
    pause_page();
    print_main_threads();
    for (uint32_t w = 0; w < sizeof(watch) / sizeof(watch[0]); w++) {
        const struct pinfo *p = 0;
        for (uint32_t i = 0; i < nprocs && !p; i++)
            if (k_strcmp(procs[i].name, watch[w]) == 0)
                p = &procs[i];
        pause_page();
        if (p)
            print_threads(p, "watched");
        else
            say("=== %s: not running (round %d, up %us) ===\n", watch[w], round_no, (unsigned)uptime());
    }
    /* Processes that used half a second or more since the last round. */
    for (uint32_t i = 0, shown = 0; i < nprocs && shown < 3; i++) {
        const struct pinfo *p = &procs[i];
        int watched = 0;
        for (uint32_t w = 0; w < sizeof(watch) / sizeof(watch[0]); w++)
            watched |= k_strcmp(p->name, watch[w]) == 0;
        if (watched || p->delta_tenths < 5 || p->pid == 0 || p->pid == sys_getpid())
            continue;
        pause_page();
        print_threads(p, "busy");
        shown++;
    }
done:
    k_memcpy(prev, procs, sizeof(procs[0]) * nprocs);
    nprev = nprocs;
}

int mon_main(void)
{
    uint32_t tv[2] = { 0, 0 };
    sys_rename(MON_PATH, MON_PREV);
    long cfd = sys_open_mode(MON_PATH, IOS_O_WRONLY | IOS_O_CREAT | IOS_O_TRUNC | IOS_O_APPEND, 0644);
    copy_fd = cfd < 0 ? -1 : (int)cfd;
    int mib[2] = { 1, 21 }; /* kern.boottime */
    uint32_t bt[2] = { 0, 0 }, len = sizeof(bt);
    if (sys_sysctl(mib, 2, bt, &len, 0, 0) >= 0)
        boot_sec = bt[0];
    sys_gettimeofday(tv);
    uint64_t hz = 0;
    if (sysctl_name("hw.tbfrequency", &hz, sizeof(hz)) == 8 && hz)
        tb_hz = hz;
    say("\n=== surniamon (pid %d) up %us: timebase %u Hz ===\n", (int)sys_getpid(), (unsigned)(tv[0] - boot_sec),
        (unsigned)tb_hz);
    kmsg_save();
    say("mon: kernel log saved to %s every 3 s\n", KMSG_PATH);
    load_symbols();
    /* Rounds at about 15 s, 60 s and 120 s after the monitor starts, then
     * every 2 minutes (uptime: the clock starts at 0 without an RTC). */
    static const uint32_t first[] = { 15, 60, 120 };
    uint32_t t0 = uptime();
    for (uint32_t r = 0;; r++) {
        uint32_t at = t0 + (r < 3 ? first[r] : 120 + 120 * (r - 2));
        /* Between rounds: a 5 s profile at most every 45 s (printed only
         * when something was busy). */
        for (;;) {
            uint32_t now = uptime();
            if (now >= at)
                break;
            if (asked) {
                asked = 0;
                say("=== Volume Down: a round, up %us ===\n", (unsigned)now);
                quick = 1;
                do_round();
                quick = 0;
                kmsg_save();
            }
            uint32_t nap = at - now < 15 ? at - now : 15;
            sleep_saving(nap * 1000);
            static uint32_t last_prof;
            if (uptime() + 6 < at && uptime() >= last_prof + 45 && snaps_on()) {
                last_prof = uptime();
                profile();
            }
        }
        do_round();
    }
    return 0;
}
