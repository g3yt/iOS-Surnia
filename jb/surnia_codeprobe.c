/*
 * surnia_codeprobe: may a process here change code that is already loaded?
 * Tweaks need it (Substrate rewrites the start of a function with mprotect or
 * vm_remap) and iOS forbids parts of it. Each way is tried in a child process
 * of its own, which may be killed for it; the results go to
 * /private/var/surnia-codeprobe.txt. Runs once per boot, changes nothing else.
 */
#include <fcntl.h>
#include <mach/mach.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>

extern void sys_icache_invalidate(void *, size_t);
extern void sys_dcache_flush(void *, size_t);
extern kern_return_t vm_remap(vm_map_t, vm_address_t *, vm_size_t, vm_address_t, int, vm_map_t, vm_address_t,
                              boolean_t, vm_prot_t *, vm_prot_t *, vm_inherit_t);
#define PAGE 4096u
static const unsigned short code42[] = { 0x202a, 0x4770 };      /* movs r0, #42; bx lr */

/* A function alone on its page, to overwrite. */
__attribute__((noinline, aligned(4096), used)) static int own(void) { __asm__ volatile("nop"); return 7; }
__attribute__((noinline, aligned(4096), used)) static int after(void) { return 8; }

static int call(void *p) { return ((int (*)(void))((uintptr_t)p | 1))(); }
static void put(void *p)
{
    memcpy(p, code42, sizeof code42);
    sys_dcache_flush(p, sizeof code42);
    sys_icache_invalidate(p, sizeof code42);
}

/* 0 worked; else the step that failed. */
static int by_mprotect(void *fn)
{
    char *f = (char *)((uintptr_t)fn & ~1u), *pg = (char *)((uintptr_t)f & ~(PAGE - 1));
    if (mprotect(pg, PAGE, PROT_READ | PROT_WRITE))
        return 1;
    put(f);
    if (mprotect(pg, PAGE, PROT_READ | PROT_EXEC))
        return 2;
    return call(f) == 42 ? 0 : 3;
}

static int by_remap(void *fn)
{
    char *f = (char *)((uintptr_t)fn & ~1u), *pg = (char *)((uintptr_t)f & ~(PAGE - 1));
    char *n = mmap(NULL, PAGE, PROT_READ | PROT_WRITE, MAP_ANON | MAP_PRIVATE, -1, 0);
    vm_address_t at = (vm_address_t)pg;
    vm_prot_t cur, max;
    if (n == MAP_FAILED)
        return 1;
    memcpy(n, pg, PAGE);
    put(n + (f - pg));
    if (mprotect(n, PAGE, PROT_READ | PROT_EXEC))
        return 2;
    if (vm_remap(mach_task_self(), &at, PAGE, 0, VM_FLAGS_OVERWRITE, mach_task_self(), (vm_address_t)n, 0, &cur, &max,
                 VM_INHERIT_COPY))
        return 4;
    return call(f) == 42 ? 0 : 3;
}

static int fresh(void *unused)
{
    (void)unused;
    char *n = mmap(NULL, PAGE, PROT_READ | PROT_WRITE, MAP_ANON | MAP_PRIVATE, -1, 0);
    if (n == MAP_FAILED)
        return 1;
    put(n);
    if (mprotect(n, PAGE, PROT_READ | PROT_EXEC))
        return 2;
    return call(n) == 42 ? 0 : 3;
}

static int wx(void *unused)
{
    (void)unused;
    char *n = mmap(NULL, PAGE, PROT_READ | PROT_WRITE | PROT_EXEC, MAP_ANON | MAP_PRIVATE, -1, 0);
    if (n == MAP_FAILED)
        return 1;
    put(n);
    return call(n) == 42 ? 0 : 3;
}

static int launchd_port(void *unused)
{
    (void)unused;
    mach_port_t t = 0;
    return task_for_pid(mach_task_self(), 1, &t) ? 1 : 0;
}

int main(void)
{
    static const struct { const char *what; int (*fn)(void *); void *arg; } t[] = {
        { "new code, written then made runnable", fresh, 0 },
        { "code writable and runnable at once", wx, 0 },
        { "own code, mprotect", by_mprotect, (void *)own },
        { "own code, vm_remap", by_remap, (void *)own },
        { "system library, mprotect", by_mprotect, (void *)getppid },
        { "system library, vm_remap", by_remap, (void *)getppid },
        { "control of process 1", launchd_port, 0 },
    };
    char line[160];
    int out = open("/private/var/surnia-codeprobe.txt", O_WRONLY | O_CREAT | O_TRUNC, 0644);
    for (unsigned i = 0; i < sizeof t / sizeof *t; i++) {
        int st = 0;
        pid_t p = fork();
        if (!p) {
            alarm(5);
            _exit(t[i].fn(t[i].arg));
        }
        if (p < 0 || waitpid(p, &st, 0) != p)
            continue;
        int n = WIFSIGNALED(st) ? snprintf(line, sizeof line, "%s: killed, signal %d\n", t[i].what, WTERMSIG(st))
              : WEXITSTATUS(st) ? snprintf(line, sizeof line, "%s: no, step %d\n", t[i].what, WEXITSTATUS(st))
                                : snprintf(line, sizeof line, "%s: works\n", t[i].what);
        write(1, line, (size_t)n);
        if (out >= 0)
            write(out, line, (size_t)n);
    }
    if (out >= 0) {
        fsync(out);
        close(out);
    }
    return own() == 7 && after() == 8 ? 0 : 1;
}
