/*
 * libFuzzer harness: the A/53 SEI / Dolby Vision RPU scan of the video
 * access units (gstplayer2/closedcaptions.c, static functions reached by
 * including the .c file; linked with cea608.c).
 * Input: [codec: bit0 0 = H.264, 1 = HEVC] [NAL length size % 5, 0 = Annex B]
 * then one access unit. The same bytes also go to CcSei and DvRpuProfile
 * directly.
 */
#include "closedcaptions.c"

/* what closedcaptions.c takes from the other files of the player */
gint64 g_last_pos_ms = 0;
void TracksMarkDirty(void)
{
}
gchar *json_escape(const gchar *str)
{
    return g_strdup(str);
}

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size);
int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size)
{
    if (size < 2)
    {
        return 0;
    }
    if (!g_cc_queue)
    {
        g_cc_queue = g_new(CcPair_t, CC_QUEUE_MAX);
    }
    g_cc_queued = 0;
    g_atomic_int_set(&g_cc_stream_feed, 0);
    g_atomic_int_set(&g_bitstream_dv, 0);
    g_atomic_int_set(&g_bitstream_hdr, 0);
    g_cc_codec = (data[0] & 1) ? 265 : 264;
    g_cc_nal_len = data[1] % 5;
    data += 2;
    size -= 2;
    CcScanAccessUnit(data, size, 1000);
    CcSei(data, size, 2000);
    (void)DvRpuProfile(data, size);
    if (g_cc_queued > CC_QUEUE_MAX)
    {
        __builtin_trap();
    }
    return 0;
}
