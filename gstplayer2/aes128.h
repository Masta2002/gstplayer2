/* AES-128 block cipher (FIPS-197), see aes128.c */
#ifndef GSTPLAYER2_AES128_H
#define GSTPLAYER2_AES128_H

#include <stdint.h>

typedef struct
{
    uint8_t rk[176]; /* 11 round keys */
} Aes128_t;

void aes128_init(Aes128_t *ctx, const uint8_t key[16]);
void aes128_encrypt(const Aes128_t *ctx, const uint8_t in[16], uint8_t out[16]);
void aes128_decrypt(const Aes128_t *ctx, const uint8_t in[16], uint8_t out[16]);

#endif
