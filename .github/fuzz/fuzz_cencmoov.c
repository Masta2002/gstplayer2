/*
 * libFuzzer harness: the MP4 box parsing of gstplayer2/cencmoov.c (moov of
 * an MP4 without fragments: stsd/sinf/schm/tenc, stsz, stts, senc,
 * saiz/saio). Static functions reached by including the .c file.
 * Input: [chunk] [dts selector] then the file from offset 0. It goes to
 * MoovData in pieces of (chunk + 1) * 64 bytes as qtdemux would read it
 * (the probe), then every track found is asked for some samples
 * (CencMoovSample, as gst2cencdec does).
 */
#include "cencmoov.c"

/* what cencmoov.c takes from the other files of the player */
gboolean CencHaveKeys(void)
{
    return TRUE;
}

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size);
int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size)
{
    MoovWatch_t w;
    size_t chunk, pos = 0;
    guint8 sel;
    guint i;
    if (size < 2)
    {
        return 0;
    }
    chunk = ((size_t)data[0] + 1) * 64;
    sel = data[1];
    data += 2;
    size -= 2;
    memset(&w, 0, sizeof(w));
    while (pos < size && !w.done)
    {
        size_t n = MIN(chunk, size - pos);
        /* exact-size copy of the piece, as a GstBuffer map would be */
        guint8 *piece = g_malloc(n);
        memcpy(piece, data + pos, n);
        MoovData(&w, pos, piece, n);
        g_free(piece);
        pos += n;
    }
    if (w.moov)
    {
        g_byte_array_unref(w.moov);
    }
    g_mutex_lock(&g_lock);
    {
        GPtrArray *tracks = g_tracks;
        guint ntracks = tracks ? tracks->len : 0;
        g_mutex_unlock(&g_lock);
        for (i = 0; i < ntracks; ++i)
        {
            const CencTrack_t *t;
            guint trackId, n, k, hint = 0;
            g_mutex_lock(&g_lock);
            t = g_ptr_array_index(g_tracks, i);
            trackId = t->trackId;
            n = t->n;
            g_mutex_unlock(&g_lock);
            for (k = 0; k < n && k < 64; ++k)
            {
                CencMoovSample_t s;
                GstClockTime dts;
                gsize sz;
                g_mutex_lock(&g_lock);
                dts = (sel & 1) ? GST_CLOCK_TIME_NONE : t->dtsNs[(k * 7 + sel) % n] + (sel & 2);
                sz = t->size[(k * 3 + sel) % n];
                g_mutex_unlock(&g_lock);
                if (CencMoovSample(trackId, dts, sz, &hint, &s))
                {
                    if (s.nsub)
                    {
                        volatile guint8 x = s.subs[(gsize)s.nsub * 6 - 1];
                        (void)x;
                    }
                    g_free(s.subs);
                }
                if (sel & 4)
                {
                    hint = (guint)k * sel; /* a stale hint */
                }
            }
        }
    }
    /* the next input starts with no tables, as CencMoovWatch does */
    g_mutex_lock(&g_lock);
    if (g_tracks)
    {
        g_ptr_array_unref(g_tracks);
        g_tracks = NULL;
    }
    g_mutex_unlock(&g_lock);
    return 0;
}
