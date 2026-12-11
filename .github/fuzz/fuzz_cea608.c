/*
 * libFuzzer harness: the CEA-608 payload extraction and decoder
 * (gstplayer2/cea608.c). Input: [payload type] [max pairs] [text size]
 * then the payload. The pairs go through the decoder, the text is built
 * into a buffer of exactly the given size after every change.
 */
#include <stdint.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>
#include "cea608.h"

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size)
{
    static Cea608Decoder dec;
    uint16_t *pairs;
    size_t max, n, k, textSize;
    char *text;
    int type;
    if (size < 3)
    {
        return 0;
    }
    type = data[0] % 5; /* 4: an unknown type */
    max = data[1];
    textSize = data[2] ? data[2] : CEA608_TEXT_MAX;
    data += 3;
    size -= 3;
    pairs = malloc((max ? max : 1) * sizeof(*pairs));
    text = malloc(textSize);
    cea608_reset(&dec);
    n = cea608_extract_field1(type, data, size, pairs, max);
    if (n > max)
    {
        __builtin_trap();
    }
    for (k = 0; k < n; ++k)
    {
        cea608_process_pair(&dec, (uint8_t)(pairs[k] >> 8), (uint8_t)pairs[k]);
        if (dec.changed)
        {
            dec.changed = 0;
            cea608_build_text(&dec, text, textSize);
            if (!memchr(text, '\0', textSize))
            {
                __builtin_trap(); /* not terminated inside its buffer */
            }
        }
    }
    /* the raw bytes as pairs as well: more decoder states */
    for (k = 0; k + 2 <= size; k += 2)
    {
        cea608_process_pair(&dec, data[k], data[k + 1]);
    }
    cea608_build_text(&dec, text, textSize);
    free(text);
    free(pairs);
    return 0;
}
