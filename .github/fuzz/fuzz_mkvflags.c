/*
 * libFuzzer harness: the Matroska forced flags (gstplayer2/mkvflags.c).
 * Input: [max] then the start of a Matroska file. forced[] has exactly
 * max % 17 bytes, so a write past max is caught.
 */
#include <stdint.h>
#include <stddef.h>
#include <stdlib.h>
#include "mkvflags.h"

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size)
{
    int max;
    guint8 *forced;
    int n;
    if (size < 1)
    {
        return 0;
    }
    max = data[0] % 17;
    forced = malloc((size_t)max);
    n = MkvSubtitleForced(data + 1, size - 1, forced, max);
    if (n > max)
    {
        __builtin_trap(); /* more flags than the room it was given */
    }
    free(forced);
    return 0;
}
