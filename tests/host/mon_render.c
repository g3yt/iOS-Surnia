/*
 * surniamon's report code (mon/main.c) on the host, with its system calls
 * answered here: a scripted set of processes (launchd, backboardd, a busy
 * daemon whose pid changes between rounds, so one process "dies"), CPU times
 * that grow, a stackshot in 10B329's layout whose frames point into the real
 * shared cache and kernel, a crash report directory. Sleeps return at once,
 * after the third round the program exits.
 *
 *   mon_render [CACHE [KERNEL_SYMS]]    print the screen output; with no
 *                                       arguments, check it (make test)
 *
 * The output is what the phone's console would show, checked for the pieces
 * each round must have, the 66-column width and the page order.
 */
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

#include "lib.h"
#include "snap.h"
#include "sys.h"

int mon_main(void);

static const char *cache_path, *ksyms_path;
static char *outbuf;
static size_t outlen, outcap;
static int echo;
static uint32_t now_sec = 1000;  /* gettimeofday; boot at 1000 + 0 */
static int rounds_seen;   /* stackshots taken */
static int listings;      /* process listings: one a round */

static void out(const char *p, size_t n)
{
    if (outlen + n + 1 > outcap) {
        outcap = (outlen + n + 1) * 2;
        outbuf = realloc(outbuf, outcap);
    }
    memcpy(outbuf + outlen, p, n);
    outlen += n;
    outbuf[outlen] = 0;
    if (echo)
        fwrite(p, 1, n, stdout);
}

static void put32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)v, p[1] = (uint8_t)(v >> 8), p[2] = (uint8_t)(v >> 16), p[3] = (uint8_t)(v >> 24);
}

static void put64(uint8_t *p, uint64_t v)
{
    put32(p, (uint32_t)v);
    put32(p + 4, (uint32_t)(v >> 32));
}

/* pid, name, threads, CPU ticks per round */
struct fake { int pid; const char *name; uint32_t threads; uint64_t cpu_per_round; };
static const struct fake fakes[] = {
    { 0, "kernel_task", 40, 19200000 },
    { 1, "launchd", 3, 1920000 },
    { 15, "configd", 6, 0 },
    { 34, "backboardd", 4, 960000 },
    { 52, "spinnerd", 2, 19200000 * 10 },  /* busy: 10 s a round */
};
#define NFAKE (sizeof(fakes) / sizeof(fakes[0]))

static int fake_pid(unsigned i)
{
    /* spinnerd restarts every round: a new pid each time */
    return fakes[i].pid == 52 ? 52 + listings : fakes[i].pid;
}

/* The kernel's message buffer, as a ring of the last KRING lines: each read
 * adds 3 lines, the tenth adds 60 (more than the ring holds, so the monitor
 * must say lines were lost). What the monitor writes to the card goes in
 * kfile. */
#define KRING 40
static unsigned klines, kreads;
static char kfile[1 << 16];
static size_t kfile_len;
static char mfile[1 << 20]; /* the monitor's copy of its pages */
static size_t mfile_len;

static long fake_kmsgbuf(uint8_t *buf, long size)
{
    klines += ++kreads == 10 ? 60 : 3;
    long n = 0;
    for (unsigned i = klines > KRING ? klines - KRING : 0; i < klines; i++)
        n += snprintf((char *)buf + n, (size_t)(size - n), "kernel line %04u: some text\n", i + 1);
    return n + 1; /* log_dmesg counts the NUL it leaves at the end */
}

static long fake_proc_info(long call, long pid, long flavor, uint8_t *buf, long size)
{
    if (call == 4)
        return fake_kmsgbuf(buf, size);
    if (call == 1) {
        listings++;
        int32_t *p = (int32_t *)buf;
        for (unsigned i = 0; i < NFAKE; i++)
            p[i] = fake_pid(NFAKE - 1 - i); /* newest first, as the kernel does */
        return (long)(NFAKE * 4);
    }
    for (unsigned i = 0; i < NFAKE; i++) {
        if (fake_pid(i) != pid)
            continue;
        memset(buf, 0, (size_t)size);
        if (flavor == 3) {
            put32(buf + 4, 2);
            put32(buf + 12, (uint32_t)pid);
            put32(buf + 16, pid ? 1 : 0);
            strncpy((char *)buf + 48, fakes[i].name, 16);
            strncpy((char *)buf + 64, fakes[i].name, 32);
            put64(buf + 120, fakes[i].pid == 52 ? 1000 + 10 * (uint32_t)listings : 1000 + (uint32_t)i);
            return 136;
        }
        if (flavor == 4) {
            put64(buf + 8, 5u << 20);
            put64(buf + 16, fakes[i].cpu_per_round * (uint64_t)listings);
            put32(buf + 84, fakes[i].threads);
            put32(buf + 88, fakes[i].pid == 52 ? 1 : 0);
            return 96;
        }
    }
    return -3; /* ESRCH */
}

/* A stackshot: kernel_task (one thread), backboardd (main thread in
 * IOKit's idRefDictionaryForObject, another blocked in the kernel), the
 * busy daemon (running in its own code). */
static long fake_stackshot(uint8_t *b, uint32_t size)
{
    uint32_t off = 0;
    struct { int pid; const char *comm; uint32_t nthreads; } tasks[] = {
        { 0, "kernel_task", 1 }, { 34, "backboardd", 2 }, { 52 + listings, "spinnerd", 1 } };
    for (unsigned t = 0; t < 3; t++) {
        uint8_t *p = b + off;
        memset(p, 0, SS_TASK_SIZE);
        put32(p, SS_TASK_MAGIC);
        put32(p + 4, (uint32_t)tasks[t].pid);
        put32(p + 8, t == 2 ? 1 : 0);
        memcpy(p + 49, tasks[t].comm, strlen(tasks[t].comm));
        off += SS_TASK_SIZE;
        if (t == 2) { /* the main executable's load address */
            memset(b + off, 0, SS_LOADINFO_SIZE);
            put32(b + off, 0x00045000);
            off += SS_LOADINFO_SIZE;
        }
        for (unsigned k = 0; k < tasks[t].nthreads; k++) {
            uint8_t *h = b + off;
            uint32_t nk = (t == 1 && k == 1) ? 4 : 0, nu = t == 0 ? 0 : 4;
            memset(h, 0, SS_THREAD_SIZE);
            put32(h, SS_THREAD_MAGIC);
            put32(h + 4, nk);
            put32(h + 8, nu);
            put64(h + 20, nk ? 0 : 0x8002e210); /* continuation: thread_tid's address, a known symbol */
            put64(h + 28, 1000 + t * 10 + k);
            put64(h + 36, 19200000ull * (t + 1));
            put32(h + 52, t == 2 ? TH_RUN : (t == 1 && k == 1) ? TH_WAIT | TH_UNINT : TH_WAIT);
            put32(h + 56, 31 + (int)k);
            off += SS_THREAD_SIZE;
            for (unsigned f = 0; f < nk; f++, off += 8) {
                /* proc_pid+10 < get_bsdtask_info+4 < a kext (hex) < proc_pid+10 */
                static const uint32_t kfr[] = { 0x8003553c + 4, 0x801d8da4 + 0x10, 0x80b2dbe8, 0x801d8da4 + 0x10 };
                put32(b + off, kfr[f]);
                put32(b + off + 4, 0);
            }
            static const uint32_t ufr[] = { 0x31d47af4 + 8, 0x2fdffe00, 0x31d47c2c + 0x21, 0x31d47f60 + 0x11 };
            for (unsigned f = 0; f < nu; f++, off += 8) {
                uint32_t pc = t == 2 ? 0x00045000 + 0x1234 + f * 0x10 : ufr[f];
                if (t == 2 && f == 3)
                    pc = 0x7f000000; /* in nothing known: hex */
                put32(b + off, f == 1 && t != 2 ? 0x31d47af4 + 0x40 : pc);
                put32(b + off + 4, 0x2fdff000);
            }
        }
    }
    if (off > size)
        abort();
    return (long)off;
}

static unsigned nsnaps;
long sys7(long num, long a0, long a1, long a2, long a3, long a4, long a5, long a6)
{
    switch (num) {
    case SYS_write:
        if (a0 == 1003) {
            if (mfile_len + (size_t)a2 > sizeof(mfile))
                abort();
            memcpy(mfile + mfile_len, (const void *)a1, (size_t)a2);
            mfile_len += (size_t)a2;
            return a2;
        }
        if (a0 == 1002) {
            if (kfile_len + (size_t)a2 > sizeof(kfile))
                abort();
            memcpy(kfile + kfile_len, (const void *)a1, (size_t)a2);
            kfile_len += (size_t)a2;
            return a2;
        }
        out((const char *)a1, (size_t)a2);
        return a2;
    case SYS_open: {
        const char *path = (const char *)a0;
        if (strcmp(path, "/System/Library/Caches/com.apple.dyld/dyld_shared_cache_armv7") == 0)
            return cache_path ? open(cache_path, O_RDONLY) : -2;
        if (strcmp(path, "/usr/share/surniamon/kernel.syms") == 0)
            return ksyms_path ? open(ksyms_path, O_RDONLY) : -2;
        if (strcmp(path, "/var/mobile/Library/Logs/CrashReporter") == 0)
            return 1000;
        if (strcmp(path, "/private/var/surnia-mon.txt") == 0)
            return a1 == (0x1 | 0x8 | 0x200 | 0x400) && a2 == 0644 ? 1003 : -22;
        if (strcmp(path, "/private/var/surnia-kmsg.txt") == 0)
            return a1 == (0x1 | 0x8 | 0x200 | 0x400) && a2 == 0644 ? 1002 : -22;
        if (strcmp(path, "/var/mobile/Library/Logs/CrashReporter/backboardd_2013-01-01-000000_iPhone.plist") == 0)
            return 1001;
        if (strcmp(path, "/private/var/surnia-snapshots") == 0)
            return getenv("NOSNAPS") ? -2 : 1004;
        return -2;
    }
    case SYS_close:
        if (a0 < 1000)
            close((int)a0);
        return 0;
    case SYS_read: {
        /* The crash report: its text inside a plist string, as ReportCrash writes it. */
        static const char report[] =
            "<plist><dict><key>description</key><string>Incident Identifier: X\n"
            "Process:         backboardd [12]\n"
            "Exception Type:  EXC_BAD_ACCESS (SIGSEGV)\n"
            "Exception Codes: KERN_INVALID_ADDRESS at 0x00000000\n"
            "Crashed Thread:  2\n"
            "\n"
            "Application Specific Information:\n"
            "assertion failed: display != NULL\n"
            "\n"
            "Thread 0:\n"
            "0   libsystem_kernel.dylib        0x3a1f2d8c 0x3a1e1000 + 15712\n"
            "\n"
            "Thread 2 Crashed:\n"
            "0   IOKit                         0x31d47afc 0x31d47000 + 2812\n"
            "1   backboardd                    0x00025107 0x00001000 + 147719\n"
            "\n"
            "Thread 2 crashed with ARM Thread State:</string></dict></plist>";
        if (a0 != 1001)
            abort();
        size_t n = sizeof(report) - 1 < (size_t)a2 ? sizeof(report) - 1 : (size_t)a2;
        memcpy((void *)a1, report, n);
        return (long)n;
    }
    case SYS_lseek:
        return (long)lseek((int)a0, 0, SEEK_END);
    case SYS_mmap: {
        void *p = mmap(0, (size_t)a1, PROT_READ, MAP_PRIVATE, (int)a4, 0);
        return p == MAP_FAILED ? -12 : (long)p;
    }
    case SYS_getpid:
        return 77;
    case SYS_select: {
        const int32_t *tv = (const int32_t *)a4;
        now_sec += (uint32_t)tv[0];
        return 0;
    }
    case SYS_sysctl: {
        const int *mib = (const int *)a0;
        uint32_t *oldlen = (uint32_t *)a3;
        if (a1 == 2 && mib[0] == 1 && mib[1] == 21) { /* kern.boottime */
            uint32_t bt[2] = { 1000, 0 };
            memcpy((void *)a2, bt, 8);
            *oldlen = 8;
            return 0;
        }
        if (a1 == 2 && mib[0] == 0 && mib[1] == 3) { /* name2oid */
            if (strncmp((const char *)a4, "hw.tbfrequency", (size_t)a5) != 0)
                return -2;
            int *oid = (int *)a2;
            oid[0] = 6, oid[1] = 999;
            *oldlen = 8;
            return 0;
        }
        if (a1 == 2 && mib[0] == 6 && mib[1] == 999) {
            uint64_t hz = 19200000;
            memcpy((void *)a2, &hz, 8);
            *oldlen = 8;
            return 0;
        }
        return -2;
    }
    case SYS_shared_region_check_np: {
        uint64_t start = 0x30000000;
        memcpy((void *)a0, &start, 8);
        return 0;
    }
    case SYS_rename:
        return -2; /* no log from a boot before */
    case SYS_fsync:
        return a0 == 1002 || a0 == 1003 ? 0 : -9;
    case SYS_proc_info:
        return fake_proc_info(a0, a1, a2, (uint8_t *)a5, a6);
    case SYS_stack_snapshot: {
        nsnaps++;
        long n = fake_stackshot((uint8_t *)a1, (uint32_t)a2);
        if ((int)a0 == -1)
            rounds_seen++;      /* a round's; the profiler's are of one pid */
        return n;
    }
    case SYS_getdirentries: {
        static int done;
        if (done++)
            return 0;
        /* one report: "backboardd_2013-01-01-000000_iPhone.plist" */
        uint8_t *b = (uint8_t *)a1;
        const char *name = "backboardd_2013-01-01-000000_iPhone.plist";
        uint8_t nl = (uint8_t)strlen(name);
        memset(b, 0, 8 + 256);
        put32(b, 1234);
        b[4] = (uint8_t)(8 + nl + 1 + 3) & ~3u;
        b[5] = 0;
        b[6] = 8;
        b[7] = nl;
        memcpy(b + 8, name, nl);
        return b[4];
    }
    }
    fprintf(stderr, "mon_render: unexpected system call %ld\n", num);
    abort();
}

int sys_gettimeofday(uint32_t out_[2])
{
    out_[0] = now_sec;
    out_[1] = 0;
    /* Stop after the fourth round's table: rounds 2 and 3 had stackshots. */
    if ((rounds_seen >= 2 || getenv("NOSNAPS")) && now_sec >= 1000 + 240) {
        out("\n", 1);
        exit(0);
    }
    return 0;
}

static int failures;

static void expect(int cond, const char *what)
{
    if (!cond) {
        fprintf(stderr, "FAIL mon_render: %s\n", what);
        failures++;
    }
}

static void check_output(void)
{
    if (getenv("NOSNAPS")) {                /* without the file on the card: no snapshot, the rest as ever */
        expect(nsnaps == 0, "no snapshot unless asked for");
        expect(strstr(outbuf, "=== mon round 2") != 0, "the table still comes");
        expect(kreads >= 12, "the kernel log still saved");
        return;
    }
    expect(nsnaps > 0, "snapshots when asked for");
    expect(strstr(outbuf, "=== surniamon (pid 77) up 0s: timebase 19200000 Hz ===") != 0, "banner");
    expect(strstr(outbuf, "=== mon round 1, up 15s: 5 processes, 1 threads running ===") != 0, "round 1 table");
    expect(strstr(outbuf, "=== mon round 2") != 0, "round 2");
    expect(strstr(outbuf, "=== backboardd pid 34 (watched): 2 threads") != 0, "backboardd page");
    expect(strstr(outbuf, "=== SpringBoard: not running (round 2") != 0, "SpringBoard absent");
    expect(strstr(outbuf, "=== spinnerd pid 54 (busy)") != 0, "busy daemon page");
    expect(strstr(outbuf, "spinnerd+1234") != 0, "main executable frame");
    expect(strstr(outbuf, " < 7efffffe") != 0, "unknown frame in hex (return address - 2)");
    expect(strstr(outbuf, "gone: spinnerd(53)") != 0, "vanished process");
    expect(strstr(outbuf, "crash reports: backboardd 1(+1)") != 0, "crash count");
    expect(strstr(outbuf, "--- backboardd crashed, first report:\n  backboardd_2013-01-01-000000_iPhone.plist\n") != 0,
           "crash summary");
    expect(strstr(outbuf, "\n  Exception Type: EXC_BAD_ACCESS (SIGSEGV)\n") != 0, "exception type");
    expect(strstr(outbuf, "\n    assertion failed: display != NULL\n") != 0, "application message");
    expect(strstr(outbuf, "\n  Thread 2 Crashed:\n    0 IOKit 0x31d47afc 0x31d47000 + 2812\n") != 0, "crashed thread");
    expect(strstr(outbuf, "=== main threads, round 1, up ") != 0, "main threads page");
    expect(strstr(outbuf, "   34 backboardd  W ") != 0, "main thread line");
    expect(strstr(outbuf, "=== securityd: not running") != 0, "securityd watched");
    /* A thread stuck uninterruptibly shows the rest of its kernel chain. */
    expect(strstr(outbuf, "\n    k: 80b2dbe8 < proc_pid+10\n") != 0 ||
               (!ksyms_path && strstr(outbuf, "\n    k: 80b2dbe8 < 801d8db4\n") != 0),
           "uninterruptible thread's kernel chain");
    expect(strstr(outbuf, "    1 launchd") != 0, "process row");
    expect(strstr(outbuf, "   54Nspinnerd") != 0, "new mark");
    expect(strstr(outbuf, "=== spinnerd pid 55 (busy)") != 0, "busy daemon page, round 3");
    /* Round 1 has stackshot pages too, after its table. */
    const char *r1 = strstr(outbuf, "=== mon round 1");
    const char *r2 = strstr(outbuf, "=== mon round 2");
    const char *bb = strstr(outbuf, "=== backboardd pid");
    expect(r1 && bb && r2 && bb > r1 && bb < r2, "first thread page in round 1");
    /* Every line fits the 66-column console. */
    int col = 0, longest = 0;
    for (const char *p = outbuf; *p; p++) {
        if (*p == '\n')
            col = 0;
        else if (++col > longest)
            longest = col;
    }
    expect(longest <= 66 + 2, "line width");

    /* The kernel log on the card: every line once, in order; one gap mark
     * where the ring overran (the tenth read), none elsewhere. */
    kfile[kfile_len < sizeof(kfile) ? kfile_len : sizeof(kfile) - 1] = 0;
    expect(kreads >= 12, "kernel log read every few seconds");
    expect(strstr(outbuf, "mon: kernel log saved to /private/var/surnia-kmsg.txt every 3 s") != 0, "kernel log note");
    expect(memchr(kfile, 0, kfile_len) == 0, "no NUL in the kernel log file");
    unsigned last = 0, gaps = 0, ordered = 1, gap_after = 0;
    for (const char *l = kfile; *l;) {
        const char *e = strchr(l, '\n');
        unsigned n;
        if (sscanf(l, "kernel line %u:", &n) == 1) {
            if (n != last + 1 && !(gap_after && n > last))
                ordered = 0;
            last = n;
            gap_after = 0;
        } else if (strncmp(l, "[surniamon: the kernel log wrapped", 34) == 0) {
            gaps++;
            gap_after = 1;
        }
        if (!e)
            break;
        l = e + 1;
    }
    expect(ordered, "kernel log lines in order, none repeated");
    expect(gaps == 1, "one gap mark, where the ring overran");
    expect(last == klines, "kernel log up to the last line read");

    /* The card's copy of the pages: everything the console got (but the
     * test's own final newline). */
    expect(mfile_len + 1 == outlen && memcmp(mfile, outbuf, mfile_len) == 0, "pages copied to the card");
    if (longest > 68)
        fprintf(stderr, "  longest line %d columns\n", longest);
}

static void finish(void)
{
    if (echo)
        return;
    check_output();
    printf("mon render test: %d failures\n", failures);
    if (failures) {
        fwrite(outbuf, 1, outlen, stderr);
        _exit(1);
    }
}

int main(int argc, char **argv)
{
    if (argc > 1) {
        cache_path = argv[1];
        ksyms_path = argc > 2 ? argv[2] : 0;
        echo = 1;
    }
    atexit(finish);
    return mon_main();
}
