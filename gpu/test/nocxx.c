/*
 * The few pieces of libc++ surnia's GL engine uses, for glbench on Apple's restore
 * RAM disk, which has no libc++. Errors end the program. Never part of the engine.
 */
#include <pthread.h>
#include <stddef.h>
#include <stdlib.h>

#pragma clang diagnostic ignored "-Wreserved-identifier"
void *_Znwm(unsigned long n) { void *p = malloc(n ? n : 1); if (!p) abort(); return p; }
void *_Znam(unsigned long n) { return _Znwm(n); }
void _ZdlPv(void *p) { free(p); }
void _ZdaPv(void *p) { free(p); }
void _ZSt9terminatev(void) { abort(); }
void *_ZNSt11logic_errorC2EPKc(void *t, const char *w) { (void)t, (void)w; abort(); }
void *_ZNSt12length_errorD1Ev(void *t) { return t; }
void *_ZNSt20bad_array_new_lengthC1Ev(void *t) { (void)t; abort(); }
void *_ZNSt20bad_array_new_lengthD1Ev(void *t) { return t; }
void *_ZTISt12length_error[4], *_ZTISt20bad_array_new_length[4], *_ZTVSt12length_error[8];
void _ZNSt3__15mutex4lockEv(pthread_mutex_t *m) { pthread_mutex_lock(m); }
void _ZNSt3__15mutex6unlockEv(pthread_mutex_t *m) { pthread_mutex_unlock(m); }
void *_ZNSt3__15mutexD1Ev(pthread_mutex_t *m) { pthread_mutex_destroy(m); return m; }
unsigned long _ZNSt3__112__next_primeEm(unsigned long n)
{
    if (n <= 2)
        return n ? 2 : 0;
    for (n |= 1;; n += 2) {
        unsigned long d = 3;
        while (d * d <= n && n % d)
            d += 2;
        if (d * d > n)
            return n;
    }
}
