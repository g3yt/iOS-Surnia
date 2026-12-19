/*
 * libios6compat: functions Mesa needs that iOS 6's libSystem lacks (GPU plan
 * step 1), built from what iOS 6 has. Linked into everything the ios6-cc
 * wrapper links. Add here only what a link against the iOS 6 stubs proves
 * missing.
 *
 * - clock_gettime (iOS 10): CLOCK_REALTIME from gettimeofday; the monotonic
 *   and uptime clocks from mach_absolute_time (it stops in sleep, like
 *   CLOCK_UPTIME_RAW; good enough for Mesa's timeouts and fences); the CPU
 *   time clocks from getrusage / thread_info.
 */
#include <errno.h>
#include <mach/mach.h>
#include <mach/mach_time.h>
#include <stdint.h>
#include <sys/resource.h>
#include <sys/time.h>
#include <time.h>

/* Darwin's clockid_t values (time.h). */
#define C_REALTIME           0
#define C_MONOTONIC_RAW      4
#define C_MONOTONIC_RAW_APPROX 5
#define C_MONOTONIC          6
#define C_UPTIME_RAW         8
#define C_UPTIME_RAW_APPROX  9
#define C_PROCESS_CPUTIME_ID 12
#define C_THREAD_CPUTIME_ID  16

static uint64_t mach_ns(void)
{
    static mach_timebase_info_data_t tb;
    if (!tb.denom)
        mach_timebase_info(&tb);
    uint64_t t = mach_absolute_time();
    /* t * numer / denom without overflowing for the timebases iOS uses */
    return t / tb.denom * tb.numer + (t % tb.denom) * tb.numer / tb.denom;
}

int clock_gettime(clockid_t id, struct timespec *ts) __asm__("_clock_gettime");
int clock_gettime(clockid_t id, struct timespec *ts)
{
    if (!ts) {
        errno = EFAULT;
        return -1;
    }
    switch ((int)id) {
    case C_REALTIME: {
        struct timeval tv;
        gettimeofday(&tv, 0);
        ts->tv_sec = tv.tv_sec;
        ts->tv_nsec = tv.tv_usec * 1000;
        return 0;
    }
    case C_MONOTONIC:
    case C_MONOTONIC_RAW:
    case C_MONOTONIC_RAW_APPROX:
    case C_UPTIME_RAW:
    case C_UPTIME_RAW_APPROX: {
        uint64_t ns = mach_ns();
        ts->tv_sec = (time_t)(ns / 1000000000u);
        ts->tv_nsec = (long)(ns % 1000000000u);
        return 0;
    }
    case C_PROCESS_CPUTIME_ID: {
        struct rusage ru;
        getrusage(RUSAGE_SELF, &ru);
        uint64_t us = (uint64_t)(ru.ru_utime.tv_sec + ru.ru_stime.tv_sec) * 1000000u +
                      (uint64_t)(ru.ru_utime.tv_usec + ru.ru_stime.tv_usec);
        ts->tv_sec = (time_t)(us / 1000000u);
        ts->tv_nsec = (long)(us % 1000000u) * 1000;
        return 0;
    }
    case C_THREAD_CPUTIME_ID: {
        thread_basic_info_data_t info;
        mach_msg_type_number_t n = THREAD_BASIC_INFO_COUNT;
        mach_port_t self = mach_thread_self();
        kern_return_t kr = thread_info(self, THREAD_BASIC_INFO, (thread_info_t)&info, &n);
        mach_port_deallocate(mach_task_self(), self);
        if (kr != KERN_SUCCESS) {
            errno = EINVAL;
            return -1;
        }
        uint64_t us = (uint64_t)(info.user_time.seconds + info.system_time.seconds) * 1000000u +
                      (uint64_t)(info.user_time.microseconds + info.system_time.microseconds);
        ts->tv_sec = (time_t)(us / 1000000u);
        ts->tv_nsec = (long)(us % 1000000u) * 1000;
        return 0;
    }
    default:
        errno = EINVAL;
        return -1;
    }
}

/*
 * Emulated thread-local storage. Apple's clang refuses __thread for targets
 * below iOS 9, and iOS 6's dyld has no thread-local variable support, so the
 * wrapper compiles as iOS 9 with -femulated-tls: each __thread access calls
 * __emutls_get_address with the variable's control block (compiler-rt's
 * emutls ABI), served here from per-thread arrays under one pthread key.
 */
#include <pthread.h>
#include <stdlib.h>
#include <string.h>

struct emutls_control {
    size_t size;
    size_t align;
    union {
        uintptr_t index;      /* 0 until the variable is first used; then 1-based */
        void *address;
    } object;
    void *value;              /* initial contents, or NULL for zeros */
};

struct emutls_array {
    uintptr_t n;
    void *data[];
};

static pthread_key_t emutls_key;
static pthread_once_t emutls_once = PTHREAD_ONCE_INIT;
static pthread_mutex_t emutls_mutex = PTHREAD_MUTEX_INITIALIZER;
static uintptr_t emutls_count;

static void emutls_free(void *p)
{
    struct emutls_array *a = p;
    for (uintptr_t i = 0; i < a->n; i++)
        free(a->data[i]);
    free(a);
}

static void emutls_init(void)
{
    pthread_key_create(&emutls_key, emutls_free);
}

void *__emutls_get_address(struct emutls_control *c)
{
    uintptr_t index = __atomic_load_n(&c->object.index, __ATOMIC_ACQUIRE);
    if (!index) {
        pthread_once(&emutls_once, emutls_init);
        pthread_mutex_lock(&emutls_mutex);
        index = c->object.index;
        if (!index) {
            index = ++emutls_count;
            __atomic_store_n(&c->object.index, index, __ATOMIC_RELEASE);
        }
        pthread_mutex_unlock(&emutls_mutex);
    }
    struct emutls_array *a = pthread_getspecific(emutls_key);
    if (!a || a->n < index) {
        uintptr_t n = index + 16;
        struct emutls_array *b = realloc(a, sizeof(*b) + n * sizeof(void *));
        if (!b)
            abort();
        for (uintptr_t i = a ? b->n : 0; i < n; i++)
            b->data[i] = 0;
        b->n = n;
        a = b;
        pthread_setspecific(emutls_key, a);
    }
    void *obj = a->data[index - 1];
    if (!obj) {
        size_t align = c->align < sizeof(void *) ? sizeof(void *) : c->align;
        if (posix_memalign(&obj, align, c->size ? c->size : 1))
            abort();
        if (c->value)
            memcpy(obj, c->value, c->size);
        else
            memset(obj, 0, c->size);
        a->data[index - 1] = obj;
    }
    return obj;
}

/*
 * open_memstream and fmemopen (iOS 11), on iOS 6's funopen. Mesa's ir3
 * compiler and util/memstream use them for shader text and disassembly.
 */
#include <stdio.h>
#include <sys/types.h>

struct memstream {
    char **bufp;
    size_t *sizep;
    char *buf;
    size_t cap, len, pos;
};

static int ms_grow(struct memstream *m, size_t need)
{
    if (need + 1 <= m->cap)
        return 0;
    size_t cap = m->cap ? m->cap : 256;
    while (cap < need + 1)
        cap *= 2;
    char *b = realloc(m->buf, cap);
    if (!b) {
        errno = ENOMEM;
        return -1;
    }
    memset(b + m->cap, 0, cap - m->cap);
    m->buf = b;
    m->cap = cap;
    *m->bufp = b;
    return 0;
}

static int ms_write(void *cookie, const char *data, int n)
{
    struct memstream *m = cookie;
    if (n < 0 || ms_grow(m, m->pos + (size_t)n))
        return -1;
    memcpy(m->buf + m->pos, data, (size_t)n);
    m->pos += (size_t)n;
    if (m->pos > m->len)
        m->len = m->pos;
    m->buf[m->len] = 0;
    *m->sizep = m->pos;
    return n;
}

static fpos_t ms_seek(void *cookie, fpos_t off, int whence)
{
    struct memstream *m = cookie;
    fpos_t base = whence == SEEK_SET ? 0 : whence == SEEK_CUR ? (fpos_t)m->pos : (fpos_t)m->len;
    fpos_t p = base + off;
    if (p < 0) {
        errno = EINVAL;
        return -1;
    }
    if (ms_grow(m, (size_t)p))
        return -1;
    m->pos = (size_t)p;
    *m->sizep = m->pos;
    return p;
}

static int ms_close(void *cookie)
{
    struct memstream *m = cookie;
    *m->bufp = m->buf;
    *m->sizep = m->len;
    free(m);
    return 0;
}

FILE *open_memstream(char **bufp, size_t *sizep)
{
    if (!bufp || !sizep) {
        errno = EINVAL;
        return NULL;
    }
    struct memstream *m = calloc(1, sizeof(*m));
    if (!m)
        return NULL;
    m->bufp = bufp;
    m->sizep = sizep;
    *bufp = NULL;
    *sizep = 0;
    if (ms_grow(m, 0)) {
        free(m);
        return NULL;
    }
    FILE *f = funopen(m, NULL, ms_write, ms_seek, ms_close);
    if (!f) {
        free(m->buf);
        free(m);
        *bufp = NULL;
    }
    return f;
}

struct fmem {
    char *buf;
    size_t size, len, pos;
    int owned, append;
};

static int fm_read(void *cookie, char *data, int n)
{
    struct fmem *m = cookie;
    size_t left = m->pos < m->len ? m->len - m->pos : 0;
    size_t k = (size_t)n < left ? (size_t)n : left;
    memcpy(data, m->buf + m->pos, k);
    m->pos += k;
    return (int)k;
}

static int fm_write(void *cookie, const char *data, int n)
{
    struct fmem *m = cookie;
    if (m->append)
        m->pos = m->len;
    size_t room = m->pos < m->size ? m->size - m->pos : 0;
    size_t k = (size_t)n < room ? (size_t)n : room;
    memcpy(m->buf + m->pos, data, k);
    m->pos += k;
    if (m->pos > m->len) {
        m->len = m->pos;
        if (m->len < m->size)
            m->buf[m->len] = 0;
    }
    if (k == 0 && n > 0) {
        errno = ENOSPC;
        return -1;
    }
    return (int)k;
}

static fpos_t fm_seek(void *cookie, fpos_t off, int whence)
{
    struct fmem *m = cookie;
    fpos_t base = whence == SEEK_SET ? 0 : whence == SEEK_CUR ? (fpos_t)m->pos : (fpos_t)m->len;
    fpos_t p = base + off;
    if (p < 0 || (size_t)p > m->size) {
        errno = EINVAL;
        return -1;
    }
    m->pos = (size_t)p;
    return p;
}

static int fm_close(void *cookie)
{
    struct fmem *m = cookie;
    if (m->owned)
        free(m->buf);
    free(m);
    return 0;
}

FILE *fmemopen(void *buf, size_t size, const char *mode)
{
    if (!size || !mode || !strchr("rwa", mode[0])) {
        errno = EINVAL;
        return NULL;
    }
    struct fmem *m = calloc(1, sizeof(*m));
    if (!m)
        return NULL;
    m->size = size;
    if (buf) {
        m->buf = buf;
    } else {
        m->buf = calloc(1, size);
        m->owned = 1;
        if (!m->buf) {
            free(m);
            return NULL;
        }
    }
    int rd = mode[0] == 'r' || strchr(mode, '+');
    int wr = mode[0] != 'r' || strchr(mode, '+');
    if (mode[0] == 'r')
        m->len = size;
    else if (mode[0] == 'w')
        m->buf[0] = 0;
    else {
        m->append = 1;
        m->len = strnlen(m->buf, size);
        m->pos = m->len;
    }
    FILE *f = funopen(m, rd ? fm_read : NULL, wr ? fm_write : NULL, fm_seek, fm_close);
    if (!f) {
        if (m->owned)
            free(m->buf);
        free(m);
    }
    return f;
}

/*
 * __sincos_stret / __sincosf_stret (iOS 7 libm): clang turns sin(x) next to
 * cos(x) into one call when the target is iOS 7 or later, and ios6-cc
 * compiles as iOS 9 (for __thread). Plain C struct returns: the same ABI.
 */
#include <math.h>

struct surnia_sincos { double s, c; };
struct surnia_sincosf { float s, c; };

struct surnia_sincos surnia_sincos_stret(double x) __asm__("___sincos_stret");
struct surnia_sincos surnia_sincos_stret(double x)
{
    struct surnia_sincos r = { sin(x), cos(x) };
    return r;
}

struct surnia_sincosf surnia_sincosf_stret(float x) __asm__("___sincosf_stret");
struct surnia_sincosf surnia_sincosf_stret(float x)
{
    struct surnia_sincosf r = { sinf(x), cosf(x) };
    return r;
}

/* __exp10 / __exp10f (iOS 7 libm): clang turns pow(10, x) into them. */
double surnia_exp10(double x) __asm__("___exp10");
double surnia_exp10(double x)
{
    return pow(10.0, x);
}

float surnia_exp10f(float x) __asm__("___exp10f");
float surnia_exp10f(float x)
{
    return powf(10.0f, x);
}
