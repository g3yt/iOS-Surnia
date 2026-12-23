/*
 * Portable freestanding helpers: formatted output, CRC-32, string/memory.
 * Built both for the device and for the host tests, so nothing here may
 * touch hardware. All memory accesses are byte-wide: the shim runs with
 * the MMU off, where data accesses are Device memory and unaligned word
 * accesses fault.
 */
#include "lib.h"

size_t k_strlen(const char *s)
{
    size_t n = 0;
    while (s[n])
        n++;
    return n;
}

int k_strcmp(const char *a, const char *b)
{
    while (*a && *a == *b) {
        a++;
        b++;
    }
    return (int)(uint8_t)*a - (int)(uint8_t)*b;
}

int k_strncmp(const char *a, const char *b, size_t n)
{
    for (; n; n--, a++, b++) {
        if (*a != *b)
            return (int)(uint8_t)*a - (int)(uint8_t)*b;
        if (!*a)
            return 0;
    }
    return 0;
}

void k_memcpy(void *dst, const void *src, size_t n)
{
    uint8_t *d = (uint8_t *)dst;
    const uint8_t *s = (const uint8_t *)src;
    if (!(((uintptr_t)d | (uintptr_t)s) & 3u))      /* whole words: much of this runs uncached */
        for (; n >= 4; n -= 4, d += 4, s += 4)
            *(volatile uint32_t *)(void *)d = *(const volatile uint32_t *)(const void *)s;
    while (n--)
        *d++ = *s++;
}

void k_memset(void *dst, int c, size_t n)
{
    uint8_t *d = (uint8_t *)dst;
    if (!((uintptr_t)d & 3u))
        for (uint32_t w = (uint8_t)c * 0x01010101u; n >= 4; n -= 4, d += 4)
            *(volatile uint32_t *)(void *)d = w;
    while (n--)
        *d++ = (uint8_t)c;
}

int k_memcmp(const void *a, const void *b, size_t n)
{
    const uint8_t *x = a, *y = b;
    for (size_t i = 0; i < n; i++)
        if (x[i] != y[i])
            return x[i] < y[i] ? -1 : 1;
    return 0;
}

/*
 * CRC-32 (IEEE 802.3, reflected, poly 0xEDB88320), same as zlib.crc32.
 * With the D-cache on (the root filesystem: ~760 MiB checked per boot) a
 * byte-wise table, built on first use; the bit-wise loop costs ~30 cycles a
 * byte. With it off, each table lookup would be one more uncached load per
 * byte, slower than the arithmetic, so the bit-wise loop stays.
 */
static uint32_t crc_table[256];

static int dcache_on(void)
{
#if defined(__arm__)
    uint32_t sctlr;
    __asm__ volatile("mrc p15, 0, %0, c1, c0, 0" : "=r"(sctlr));
    return (sctlr & (1u << 2)) != 0;
#else
    return 1;
#endif
}

uint32_t crc32(uint32_t crc, const void *data, size_t len)
{
    if (!dcache_on()) {
        const uint8_t *p = (const uint8_t *)data;
        crc = ~crc;
        while (len--) {
            crc ^= *p++;
            for (int k = 0; k < 8; k++)
                crc = (crc >> 1) ^ (0xEDB88320u & (0u - (crc & 1u)));
        }
        return ~crc;
    }
    if (!crc_table[1])
        for (uint32_t i = 0; i < 256; i++) {
            uint32_t c = i;
            for (int k = 0; k < 8; k++)
                c = (c >> 1) ^ (0xEDB88320u & (0u - (c & 1u)));
            crc_table[i] = c;
        }
    const uint8_t *p = (const uint8_t *)data;
    crc = ~crc;
    while (len--)
        crc = (crc >> 8) ^ crc_table[(crc ^ *p++) & 0xFFu];
    return ~crc;
}

struct outbuf {
    char *buf;
    size_t size;
    size_t len;
};

static void out_ch(struct outbuf *o, char c)
{
    if (o->len + 1 < o->size)
        o->buf[o->len] = c;
    o->len++;
}

static void out_num(struct outbuf *o, uint64_t v, unsigned base, int upper,
                    int neg, int width, int zero, int left)
{
    char tmp[24];
    const char *digits = upper ? "0123456789ABCDEF" : "0123456789abcdef";
    int n = 0;

    do {
        /* base is 10 or 16; 64-bit division by a constant stays in libgcc. */
        tmp[n++] = digits[v % base];
        v /= base;
    } while (v);
    if (neg)
        tmp[n++] = '-';

    int pad = width > n ? width - n : 0;
    if (!left && zero && neg) {
        /* sign goes before zero padding */
        out_ch(o, '-');
        n--;
    }
    if (!left)
        while (pad-- > 0)
            out_ch(o, zero ? '0' : ' ');
    while (n > 0)
        out_ch(o, tmp[--n]);
    if (left)
        while (pad-- > 0)
            out_ch(o, ' ');
}

int k_vsnprintf(char *buf, size_t size, const char *fmt, va_list ap)
{
    struct outbuf o = { buf, size, 0 };

    for (; *fmt; fmt++) {
        if (*fmt != '%') {
            out_ch(&o, *fmt);
            continue;
        }
        fmt++;
        int zero = 0, left = 0, width = 0, lng = 0;
        for (;; fmt++) {
            if (*fmt == '0')
                zero = 1;
            else if (*fmt == '-')
                left = 1;
            else
                break;
        }
        while (*fmt >= '0' && *fmt <= '9')
            width = width * 10 + (*fmt++ - '0');
        int prec = -1;
        if (*fmt == '.') {
            fmt++;
            prec = 0;
            if (*fmt == '*') {
                prec = va_arg(ap, int);
                fmt++;
            } else {
                while (*fmt >= '0' && *fmt <= '9')
                    prec = prec * 10 + (*fmt++ - '0');
            }
        }
        while (*fmt == 'l') {
            lng++;
            fmt++;
        }

        switch (*fmt) {
        case 'c':
            out_ch(&o, (char)va_arg(ap, int));
            break;
        case 's': {
            const char *s = va_arg(ap, const char *);
            if (!s)
                s = "(null)";
            int n = 0;
            while (s[n] && (prec < 0 || n < prec))
                n++;
            int pad = width > n ? width - n : 0;
            if (!left)
                while (pad-- > 0)
                    out_ch(&o, ' ');
            for (int i = 0; i < n; i++)
                out_ch(&o, s[i]);
            if (left)
                while (pad-- > 0)
                    out_ch(&o, ' ');
            break;
        }
        case 'd':
        case 'i': {
            int64_t v = lng >= 2 ? va_arg(ap, long long) : lng ? va_arg(ap, long) : va_arg(ap, int);
            int neg = v < 0;
            uint64_t u = neg ? (uint64_t)0 - (uint64_t)v : (uint64_t)v;
            out_num(&o, u, 10, 0, neg, width, zero, left);
            break;
        }
        case 'u':
        case 'x':
        case 'X': {
            uint64_t v = lng >= 2 ? va_arg(ap, unsigned long long)
                       : lng ? va_arg(ap, unsigned long) : va_arg(ap, unsigned int);
            out_num(&o, v, *fmt == 'u' ? 10 : 16, *fmt == 'X', 0, width, zero, left);
            break;
        }
        case 'p':
            out_ch(&o, '0');
            out_ch(&o, 'x');
            out_num(&o, (uintptr_t)va_arg(ap, void *), 16, 0, 0, (int)(2 * sizeof(void *)), 1, 0);
            break;
        case '%':
            out_ch(&o, '%');
            break;
        case '\0':
            fmt--;
            break;
        default:
            out_ch(&o, '%');
            out_ch(&o, *fmt);
            break;
        }
    }
    if (o.size)
        o.buf[o.len < o.size ? o.len : o.size - 1] = '\0';
    return (int)o.len;
}

int k_snprintf(char *buf, size_t size, const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    int n = k_vsnprintf(buf, size, fmt, ap);
    va_end(ap);
    return n;
}

/*
 * UBSan does not check volatile accesses, so host builds (-DSHIM_HOST)
 * check the word accesses here themselves: on the phone a misaligned one
 * is an alignment fault.
 */
#ifdef SHIM_HOST
#include <stdio.h>
#include <stdlib.h>
#define WORD_OK(p) do { if ((uintptr_t)(p) & 3u) { \
    fprintf(stderr, "%s: misaligned word access %p\n", __func__, (const void *)(p)); abort(); } } while (0)
#else
#define WORD_OK(p) ((void)0)
#endif

void k_copy32(void *dst, const void *src, size_t n)
{
    volatile uint8_t *d = dst;
    const uint8_t *s = src;
    while (n && ((uintptr_t)d & 3u)) {
        *d++ = *s++;
        n--;
    }
    if (((uintptr_t)s & 3u) == 0) {
        volatile uint32_t *dw = (volatile uint32_t *)(uintptr_t)d;
        const uint32_t *sw = (const uint32_t *)(const void *)s;
        for (; n >= 4; n -= 4) {
            WORD_OK(dw);
            WORD_OK(sw);
            *dw++ = *sw++;
        }
        d = (volatile uint8_t *)dw;
        s = (const uint8_t *)sw;
    }
    while (n--)
        *d++ = *s++;
}

void k_fill32(void *dst, uint32_t word, size_t n)
{
    volatile uint8_t *d = dst;
    while (n && ((uintptr_t)d & 3u)) {
        *d = (uint8_t)(word >> (8u * ((uintptr_t)d & 3u)));
        d++;
        n--;
    }
    volatile uint32_t *dw = (volatile uint32_t *)(uintptr_t)d;
    for (; n >= 4; n -= 4) {
        WORD_OK(dw);
        *dw++ = word;
    }
    d = (volatile uint8_t *)dw;
    for (uint32_t i = 0; n--; i++)
        *d++ = (uint8_t)(word >> (8u * i));
}
