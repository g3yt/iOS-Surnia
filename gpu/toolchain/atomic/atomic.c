/*
 * libatomic for armv7-apple-ios6.0 (GPU plan step 1).
 *
 * In Apple's armv7 ABI a uint64_t is only 4-byte aligned, so clang lowers
 * 64-bit (and odd-sized) __atomic_* operations to library calls, which iOS 6
 * has no library for. ldrexd/strexd would fault on a 4-byte-aligned address,
 * so these take a spinlock from a small table hashed by address (as
 * compiler-rt's atomic.c does). Every access to a given address goes through
 * the same lock, so the operations are atomic with respect to each other.
 * Mesa uses 64-bit atomics for counters and fences, off the hot path.
 */
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#define NLOCKS 64u
static volatile uint32_t locks[NLOCKS];

static volatile uint32_t *lock_for(const volatile void *p)
{
    uintptr_t a = (uintptr_t)p;
    return &locks[((a >> 3) ^ (a >> 9)) % NLOCKS];
}

static void lock(volatile uint32_t *l)
{
    while (__sync_lock_test_and_set(l, 1u))
        while (*l)
            __asm__ volatile("yield");
}

static void unlock(volatile uint32_t *l)
{
    __sync_lock_release(l);
}

uint64_t __atomic_load_8(const volatile void *p, int order)
{
    (void)order;
    volatile uint32_t *l = lock_for(p);
    lock(l);
    uint64_t v;
    memcpy(&v, (const void *)p, 8);
    unlock(l);
    return v;
}

void __atomic_store_8(volatile void *p, uint64_t v, int order)
{
    (void)order;
    volatile uint32_t *l = lock_for(p);
    lock(l);
    memcpy((void *)p, &v, 8);
    unlock(l);
}

uint64_t __atomic_exchange_8(volatile void *p, uint64_t v, int order)
{
    (void)order;
    volatile uint32_t *l = lock_for(p);
    lock(l);
    uint64_t old;
    memcpy(&old, (const void *)p, 8);
    memcpy((void *)p, &v, 8);
    unlock(l);
    return old;
}

_Bool __atomic_compare_exchange_8(volatile void *p, void *expected, uint64_t desired, _Bool weak, int success,
                                  int failure)
{
    (void)weak;
    (void)success;
    (void)failure;
    volatile uint32_t *l = lock_for(p);
    lock(l);
    uint64_t cur;
    memcpy(&cur, (const void *)p, 8);
    _Bool ok = memcmp(&cur, expected, 8) == 0;
    if (ok)
        memcpy((void *)p, &desired, 8);
    else
        memcpy(expected, &cur, 8);
    unlock(l);
    return ok;
}

#define FETCH_OP(name, op)                                              \
    uint64_t __atomic_fetch_##name##_8(volatile void *p, uint64_t v, int order) \
    {                                                                   \
        (void)order;                                                    \
        volatile uint32_t *l = lock_for(p);                             \
        lock(l);                                                        \
        uint64_t old, nv;                                               \
        memcpy(&old, (const void *)p, 8);                               \
        nv = old op v;                                                  \
        memcpy((void *)p, &nv, 8);                                      \
        unlock(l);                                                      \
        return old;                                                     \
    }                                                                   \
    uint64_t __atomic_##name##_fetch_8(volatile void *p, uint64_t v, int order) \
    {                                                                   \
        return __atomic_fetch_##name##_8(p, v, order) op v;             \
    }

FETCH_OP(add, +)
FETCH_OP(sub, -)
FETCH_OP(and, &)
FETCH_OP(or, |)
FETCH_OP(xor, ^)

/* The generic (any-size) forms, for structs and odd sizes. Their names are
 * clang builtins, so they are defined under other C names with the real
 * symbol names as assembler labels (as compiler-rt does). */
#define GENERIC(name) __asm__("___atomic_" #name)
void surnia_atomic_load(size_t n, const volatile void *src, void *dst, int order) GENERIC(load);
void surnia_atomic_store(size_t n, volatile void *dst, void *src, int order) GENERIC(store);
void surnia_atomic_exchange(size_t n, volatile void *p, void *val, void *old, int order) GENERIC(exchange);
_Bool surnia_atomic_compare_exchange(size_t n, volatile void *p, void *expected, void *desired, int success,
                                     int failure) GENERIC(compare_exchange);
void surnia_atomic_load(size_t n, const volatile void *src, void *dst, int order)
{
    (void)order;
    volatile uint32_t *l = lock_for(src);
    lock(l);
    memcpy(dst, (const void *)src, n);
    unlock(l);
}

void surnia_atomic_store(size_t n, volatile void *dst, void *src, int order)
{
    (void)order;
    volatile uint32_t *l = lock_for(dst);
    lock(l);
    memcpy((void *)dst, src, n);
    unlock(l);
}

void surnia_atomic_exchange(size_t n, volatile void *p, void *val, void *old, int order)
{
    (void)order;
    volatile uint32_t *l = lock_for(p);
    lock(l);
    memcpy(old, (const void *)p, n);
    memcpy((void *)p, val, n);
    unlock(l);
}

_Bool surnia_atomic_compare_exchange(size_t n, volatile void *p, void *expected, void *desired, int success,
                                int failure)
{
    (void)success;
    (void)failure;
    volatile uint32_t *l = lock_for(p);
    lock(l);
    _Bool ok = memcmp((const void *)p, expected, n) == 0;
    if (ok)
        memcpy((void *)p, desired, n);
    else
        memcpy(expected, (const void *)p, n);
    unlock(l);
    return ok;
}
