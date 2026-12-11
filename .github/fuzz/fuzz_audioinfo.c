/*
 * libFuzzer harness: the E-AC-3 / AC-3 / DTS frame header parsers of
 * gstplayer2/audioinfo.c (static functions reached by including the .c
 * file). Input: one audio buffer as the pad probe sees it; every parser
 * runs on it, as AudioInfoProbe calls them for E-AC-3 and DTS streams.
 */
#include "audioinfo.c"

/* what audioinfo.c takes from the other files of the player */
void TracksMarkDirty(void)
{
}

static volatile guint g_sink;

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size);
int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size)
{
    const char *p;
    guint acc = 0;
    acc += Eac3DependentChannels(data, size);
    acc += Eac3Channels(data, size);
    acc += Ac3CoreChannels(data, size);
    acc += Eac3HasAtmos(data, size) ? 1 : 0;
    p = DtsProfile(data, size);
    if (p)
    {
        acc += (guint)strlen(p);
    }
    acc += DtsXllChannels(data, size);
    acc += DtsExssChannels(data, size);
    g_sink += acc;
    return 0;
}
