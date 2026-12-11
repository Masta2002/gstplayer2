/*
 * libFuzzer harness: the CENC sample decryption and the --key parsing of
 * gstplayer2/cencdec.c (static functions reached by including the .c file;
 * linked with aes128.c and cencmoov.c).
 * Input: [flags]
 *   flags & 0x80: the rest is a --key argument for CencAddKey
 *   else: [crypt/skip nibbles] [iv 16] [nsub] [subs length] [subs] [sample]
 *         flags & 1: cbcs, flags & 2: with the subsample map
 * The key is fixed (a0b1c2d3e4f5061728394a5b6c7d8e9f, as the CI test).
 */
#include "cencdec.c"

static const Aes128_t *FixedKey(void)
{
    static Aes128_t aes;
    static gboolean init = FALSE;
    if (!init)
    {
        static const guint8 key[16] = { 0xa0, 0xb1, 0xc2, 0xd3, 0xe4, 0xf5, 0x06, 0x17,
                                        0x28, 0x39, 0x4a, 0x5b, 0x6c, 0x7d, 0x8e, 0x9f };
        aes128_init(&aes, key);
        init = TRUE;
    }
    return &aes;
}

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size);
int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size)
{
    guint8 flags;
    if (size < 1)
    {
        return 0;
    }
    flags = data[0];
    ++data;
    --size;
    if (flags & 0x80)
    {
        char *arg = g_strndup((const char *)data, size);
        g_nkeys = 0;
        if (CencAddKey(arg))
        {
            guint8 kid[16] = { 0 };
            (void)FindKey(kid);
            (void)FindKey(NULL);
        }
        g_free(arg);
        g_nkeys = 0;
        return 0;
    }
    if (size < 19)
    {
        return 0;
    }
    {
        guint crypt = data[0] >> 4, skip = data[0] & 15;
        guint8 iv[16];
        guint nsub = data[17];
        size_t subsLen = data[18];
        guint8 *subs = NULL, *sample;
        size_t sampleLen;
        memcpy(iv, data + 1, 16);
        data += 19;
        size -= 19;
        if (subsLen > size)
        {
            subsLen = size;
        }
        if (flags & 2)
        {
            subs = g_malloc(subsLen ? subsLen : 1);
            memcpy(subs, data, subsLen);
        }
        else
        {
            subsLen = 0;
        }
        data += subsLen;
        size -= subsLen;
        sampleLen = size;
        sample = g_malloc(sampleLen ? sampleLen : 1);
        memcpy(sample, data, sampleLen);
        Decrypt(FixedKey(), (flags & 1) != 0, iv, crypt, skip, subs, subsLen, (flags & 2) ? nsub : 0, sample,
                sampleLen);
        g_free(sample);
        g_free(subs);
    }
    return 0;
}
