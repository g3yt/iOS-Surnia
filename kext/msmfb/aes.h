/*
 * AES (FIPS-197) and CBC, in plain C: no kernel or hardware dependency, so
 * the host tests (tests/host/test_aes.c) run the same code as the kext.
 *
 * One 1 KiB lookup table per direction (rotated for the other three
 * columns), built by aes_init() from GF(2^8) arithmetic into memory the caller gives: call it once
 * before anything else. Not constant-time; the engine that uses it
 * (aesdev.c) is a stand-in for the iPhone's AES hardware and keeps no
 * secrets worth the name (see there).
 */
#ifndef MSMFB_AES_H
#define MSMFB_AES_H

#include <stddef.h>
#include <stdint.h>

#define AES_BLOCK 16u

struct aes_key {
    uint32_t rk[60];     /* round keys, 4 * (rounds + 1) words */
    int rounds;          /* 10, 12 or 14 */
};

/* tables: AES_TABLE_WORDS words that stay valid while AES is in use (the
 * kext allocates them: its prelinked slot has no room for 2 KiB of bss). */
#define AES_TABLE_WORDS 512
void aes_init(uint32_t tables[AES_TABLE_WORDS]);

/* bits = 128, 192 or 256. Returns 0, or -1 for another size. */
int aes_set_encrypt_key(struct aes_key *k, const uint8_t *key, unsigned bits);
int aes_set_decrypt_key(struct aes_key *k, const uint8_t *key, unsigned bits);

/* One block; in and out may be the same buffer. */
void aes_encrypt_block(const struct aes_key *k, const uint8_t in[16], uint8_t out[16]);
void aes_decrypt_block(const struct aes_key *k, const uint8_t in[16], uint8_t out[16]);

/*
 * CBC over len bytes (a multiple of 16), with a key set up for the same
 * direction. iv holds the chaining value in and out: afterwards it is the
 * last ciphertext block, so consecutive calls continue one CBC stream. in
 * and out may be the same buffer.
 */
void aes_cbc_encrypt(const struct aes_key *k, uint8_t iv[16], const uint8_t *in, uint8_t *out, size_t len);
void aes_cbc_decrypt(const struct aes_key *k, uint8_t iv[16], const uint8_t *in, uint8_t *out, size_t len);

/*
 * The stand-in for a device's UID key (kext/msmfb/aesdev.c): 32 bytes,
 * AES-256-ECB under a fixed key of two blocks that hold chip_id (/chosen
 * unique-chip-id). Fixed, public inputs: unique per phone, not secret.
 * Changing it makes keybags written before the change unreadable.
 */
void aes_standin_uid(uint64_t chip_id, uint8_t uid[32]);

#endif
