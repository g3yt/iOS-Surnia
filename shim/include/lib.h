/* Freestanding helpers shared by the shim and the host tests. */
#ifndef SURNIA_LIB_H
#define SURNIA_LIB_H

#include <stdarg.h>
#include <stddef.h>
#include <stdint.h>

/* printf subset: %c %s %d %i %u %x %X %p %% with '0', '-', width, and l/ll. */
int k_vsnprintf(char *buf, size_t size, const char *fmt, va_list ap);
int k_snprintf(char *buf, size_t size, const char *fmt, ...)
    __attribute__((format(printf, 3, 4)));

uint32_t crc32(uint32_t crc, const void *data, size_t len);

/* Unaligned-safe little/big endian loads (byte accesses only). */
static inline uint32_t ld_le32(const void *p)
{
    const uint8_t *b = (const uint8_t *)p;
    return (uint32_t)b[0] | ((uint32_t)b[1] << 8) | ((uint32_t)b[2] << 16) | ((uint32_t)b[3] << 24);
}

static inline uint32_t ld_be32(const void *p)
{
    const uint8_t *b = (const uint8_t *)p;
    return ((uint32_t)b[0] << 24) | ((uint32_t)b[1] << 16) | ((uint32_t)b[2] << 8) | (uint32_t)b[3];
}

static inline uint64_t ld_be64(const void *p)
{
    const uint8_t *b = (const uint8_t *)p;
    return ((uint64_t)ld_be32(b) << 32) | ld_be32(b + 4);
}

static inline void st_le32(void *p, uint32_t v)
{
    uint8_t *b = (uint8_t *)p;
    b[0] = (uint8_t)v;
    b[1] = (uint8_t)(v >> 8);
    b[2] = (uint8_t)(v >> 16);
    b[3] = (uint8_t)(v >> 24);
}

static inline void st_le16(void *p, uint16_t v)
{
    uint8_t *b = (uint8_t *)p;
    b[0] = (uint8_t)v;
    b[1] = (uint8_t)(v >> 8);
}

size_t k_strlen(const char *s);
int k_strcmp(const char *a, const char *b);
int k_strncmp(const char *a, const char *b, size_t n);
void k_memcpy(void *dst, const void *src, size_t n);
void k_memset(void *dst, int c, size_t n);
int k_memcmp(const void *a, const void *b, size_t n);
/*
 * Bulk copy / fill for memory written with the MMU off, where every data
 * access is Strongly-ordered and an unaligned word access is an alignment
 * fault. Unaligned heads and tails go byte by byte; the aligned middle is
 * done in words. k_fill32 keeps the pattern in phase with the aligned
 * words around it (byte at address a = byte (a & 3) of word).
 */
void k_copy32(void *dst, const void *src, size_t n);
void k_fill32(void *dst, uint32_t word, size_t n);

#endif
