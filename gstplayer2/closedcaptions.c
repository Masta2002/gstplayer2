/*
 * CEA-608 closed captions (CC1) out of the video stream, as servicemp3 of
 * openATV enigma2 does it: h264parse / h265parse / mpegvideoparse attach the
 * A/53 caption data as GstVideoCaptionMeta, a probe on the dvb video sink's
 * pad collects the byte pairs with their stream time, the main loop decodes
 * them (cea608.c) and sends the text as PLAYBACK_SUBTITLE.
 *
 * The cues of a front end must not overlap (ServiceApp shows overlapping
 * text cues together) and must arrive before their time. The sink reads
 * ahead of the picture, so the decoding runs CC_REORDER_MS behind the newest
 * video buffer and sends each text in pieces that end where the next change
 * is or where the decoded data ends - the next piece starts there.
 *
 * The track appears in s_l as id CC_TRACK_ID ("S_TEXT/EIA608", title "CC1")
 * once caption data came; selecting it switches playbin's text stream off.
 *
 * A CEA-608 subtitle stream of its own (MOV / MP4 c608: qtdemux gives
 * closedcaption/x-cea-608) is an ordinary text track of playbin; while it is
 * the selected one the subtitle sink feeds its pairs into the same queue
 * and decoder (CcStreamBuffer) instead of the video's.
 */
#include <stdio.h>
#include <string.h>
#include <gst/video/video.h>

#include "backend-internal.h"
#include "cea608.h"

#define CC_QUEUE_MAX 8192
/* B frames: captions come in decode order, pairs are sorted by PTS once
 * no earlier PTS can come any more */
#define CC_REORDER_MS 300
/* a caption that stays unchanged this long is taken off (as servicemp3) */
#define CC_EXPIRE_MS 10000
/* the shortest piece sent while a text stays */
#define CC_PIECE_MS 500

typedef struct
{
    gint64 ms;
    guint16 pair;
} CcPair_t;

static GMutex g_cc_lock;
static GstElement *g_cc_sink = NULL;     /* the sink the probe is on */
static GstPad *g_cc_pad = NULL;
static gulong g_cc_probe = 0;
static GstSegment g_cc_segment;
static gboolean g_cc_have_segment = FALSE;
static GstClockTime g_cc_last_pts = GST_CLOCK_TIME_NONE;  /* for SEIs without a PTS */
static GstClockTime g_cc_last_dts = GST_CLOCK_TIME_NONE;
static CcPair_t *g_cc_queue = NULL;       /* sorted by ms */
static guint g_cc_queued = 0;
static gint64 g_cc_horizon = -1;          /* newest video buffer, stream ms */
static gboolean g_cc_flushed = FALSE;     /* a flush came: reset in the main loop */
static gint g_cc_seen = 0;                /* caption data came (atomic) */
static gint g_cc_stream_feed = 0;         /* a CEA-608 subtitle stream is selected (atomic) */

/* main thread only */
gboolean g_cc_enabled = FALSE;
static gboolean g_cc_stream = FALSE;      /* decode the CEA-608 subtitle stream */
static Cea608Decoder g_cc_dec;
static gchar g_cc_text[CEA608_TEXT_MAX];
static gint64 g_cc_text_start = -1;       /* where the text began */
static gint64 g_cc_sent_until = -1;       /* the end of the last piece */

/* without a parser in front of the sink (MP4 avc goes to dvbvideosink as it
 * is) nobody attaches the caption meta: the probe reads the A/53 SEI itself */
static int g_cc_codec = 0;                /* 264, 265 or 0 (other) */
static int g_cc_nal_len = 0;              /* avc / hvc length size, 0 = Annex B */
static int g_cc_scan_misses = 0;          /* frames searched without captions */
gint g_bitstream_hdr = 0;
gint g_bitstream_dv = 0;

static void CcEnqueue(gint64 ms, guint16 pair);

/* a pair of the video's captions: not while a caption stream is decoded,
 * the two would mix in the decoder */
static void CcEnqueueVideo(gint64 ms, guint16 pair)
{
    if (!g_atomic_int_get(&g_cc_stream_feed))
    {
        CcEnqueue(ms, pair);
    }
}

/* the video caps: codec and how the NAL units are framed */
static void CcTakeCaps(GstCaps *caps)
{
    const GstStructure *s = (caps && gst_caps_get_size(caps) > 0) ? gst_caps_get_structure(caps, 0) : NULL;
    const gchar *name = s ? gst_structure_get_name(s) : NULL;
    GstBuffer *cd = NULL;
    g_cc_codec = 0;
    g_cc_nal_len = 0;
    g_cc_scan_misses = 0;
    if (!name)
    {
        return;
    }
    if (!strcmp(name, "video/x-h264"))
    {
        g_cc_codec = 264;
    }
    else if (!strcmp(name, "video/x-h265"))
    {
        g_cc_codec = 265;
    }
    if (g_cc_codec && gst_structure_get(s, "codec_data", GST_TYPE_BUFFER, &cd, NULL) && cd)
    {
        GstMapInfo map;
        if (gst_buffer_map(cd, &map, GST_MAP_READ))
        {
            /* avcC: byte 4, hvcC: byte 21 - lengthSizeMinusOne in the low bits */
            if (264 == g_cc_codec && map.size > 4)
            {
                g_cc_nal_len = (map.data[4] & 0x03) + 1;
            }
            else if (265 == g_cc_codec && map.size > 21)
            {
                g_cc_nal_len = (map.data[21] & 0x03) + 1;
            }
            gst_buffer_unmap(cd, &map);
        }
        gst_buffer_unref(cd); /* gst_structure_get gave a reference */
    }
}

/* one SEI NAL (header removed, emulation prevention bytes still in it):
 * the cc_data of user_data_registered_itu_t_t35 "GA94" type 3 */
static gboolean CcSei(const guint8 *nal, gsize size, gint64 ms)
{
    guint8 rbsp[2048];
    gsize n = 0, i, zeros = 0, pos = 0;
    gboolean any = FALSE;
    for (i = 0; i < size && n < sizeof(rbsp); ++i)
    {
        if (zeros >= 2 && 0x03 == nal[i])
        {
            zeros = 0;
            continue; /* emulation prevention */
        }
        zeros = (0 == nal[i]) ? zeros + 1 : 0;
        rbsp[n++] = nal[i];
    }
    while (pos + 2 <= n && 0x80 != rbsp[pos])
    {
        guint type = 0, len = 0;
        while (pos < n && 0xFF == rbsp[pos])
        {
            type += 255;
            ++pos;
        }
        if (pos >= n)
        {
            break;
        }
        type += rbsp[pos++];
        while (pos < n && 0xFF == rbsp[pos])
        {
            len += 255;
            ++pos;
        }
        if (pos >= n)
        {
            break;
        }
        len += rbsp[pos++];
        if (pos + len > n)
        {
            break;
        }
        /* country 0xB5 (USA), provider 0x0031, "GA94", type 3 = cc_data */
        if (4 == type && len >= 10 && 0xB5 == rbsp[pos] && 0x00 == rbsp[pos + 1] && 0x31 == rbsp[pos + 2] &&
            !memcmp(rbsp + pos + 3, "GA94", 4) && 0x03 == rbsp[pos + 7])
        {
            guint count = rbsp[pos + 8] & 0x1F;
            const guint8 *cc = rbsp + pos + 10;
            guint16 pairs[32];
            size_t k, got;
            if (10 + count * 3 <= len)
            {
                got = cea608_extract_field1(CEA608_PAYLOAD_708_RAW, cc, count * 3, pairs, G_N_ELEMENTS(pairs));
                for (k = 0; k < got; ++k)
                {
                    if (pairs[k] & 0x7f7f)
                    {
                        any = TRUE;
                    }
                    CcEnqueueVideo(ms, pairs[k]);
                }
            }
        }
        /* HEVC HDR metadata (OpenViX hevc_hdr.cpp): mastering display colour
         * volume (137) / content light level (144) = HDR10, alternative
         * transfer characteristics (147) 18 = HLG */
        else if (265 == g_cc_codec && (137 == type || 144 == type || (147 == type && len >= 1 && 18 == rbsp[pos])))
        {
            int hdr = (147 == type) ? 2 : 1;
            if (g_atomic_int_get(&g_bitstream_hdr) != hdr && (2 == hdr || 0 == g_atomic_int_get(&g_bitstream_hdr)))
            {
                g_atomic_int_set(&g_bitstream_hdr, hdr);
                TracksMarkDirty(); /* v_c again */
            }
        }
        pos += len;
    }
    return any;
}

/* bits of an RBSP, MSB first (out of data: zeros, ok cleared) */
typedef struct
{
    const guint8 *d;
    gsize size;
    gsize bit;
    gboolean ok;
} Bits_t;

static guint BitsGet(Bits_t *b, int n)
{
    guint v = 0;
    while (n-- > 0)
    {
        if (b->bit >= b->size * 8)
        {
            b->ok = FALSE;
            return 0;
        }
        v = (v << 1) | ((b->d[b->bit >> 3] >> (7 - (b->bit & 7))) & 1);
        ++b->bit;
    }
    return v;
}

static guint BitsUe(Bits_t *b)
{
    int zeros = 0;
    while (b->ok && 0 == BitsGet(b, 1) && zeros < 31)
    {
        ++zeros;
    }
    return b->ok ? ((1u << zeros) - 1 + BitsGet(b, zeros)) : 0;
}

/*
 * A Dolby Vision RPU (HEVC NAL type 62, header removed, emulation prevention
 * still in it): the profile from its header as dovi_tool derives it
 * (vdr_rpu_profile 0 + full range = 5; 1 = 8, or 7 / 4 with an enhancement
 * layer). 0 when it is none
 */
static int DvRpuProfile(const guint8 *nal, gsize size)
{
    guint8 rbsp[64];
    gsize n = 0, i, zeros = 0;
    Bits_t b;
    guint rpuType, rpuFormat, profile, coefType, fullRange;
    guint vdrDepth = 0, elFilter = 0, noResidual = 0;
    for (i = 0; i < size && n < sizeof(rbsp); ++i)
    {
        if (zeros >= 2 && 0x03 == nal[i])
        {
            zeros = 0;
            continue;
        }
        zeros = (0 == nal[i]) ? zeros + 1 : 0;
        rbsp[n++] = nal[i];
    }
    if (n < 4 || 0x19 != rbsp[0])
    {
        return 0;
    }
    b.d = rbsp + 1;
    b.size = n - 1;
    b.bit = 0;
    b.ok = TRUE;
    rpuType = BitsGet(&b, 6);
    rpuFormat = BitsGet(&b, 11);
    if (2 != rpuType)
    {
        return 0;
    }
    profile = BitsGet(&b, 4);
    BitsGet(&b, 4);                         /* vdr_rpu_level */
    if (!BitsGet(&b, 1))                    /* vdr_seq_info_present_flag */
    {
        return 0;
    }
    BitsGet(&b, 1);                         /* chroma_resampling_explicit_filter_flag */
    coefType = BitsGet(&b, 2);
    if (0 == coefType)
    {
        BitsUe(&b);                         /* coefficient_log2_denom */
    }
    BitsGet(&b, 2);                         /* vdr_rpu_normalized_idc */
    fullRange = BitsGet(&b, 1);
    if (0 == (rpuFormat & 0x700))
    {
        BitsUe(&b);                         /* bl_bit_depth_minus8 */
        BitsUe(&b);                         /* el_bit_depth_minus8 */
        vdrDepth = BitsUe(&b);              /* vdr_bit_depth_minus8 */
        BitsGet(&b, 1);                     /* spatial_resampling_filter_flag */
        BitsGet(&b, 3);                     /* reserved */
        elFilter = BitsGet(&b, 1);
        noResidual = BitsGet(&b, 1);
    }
    if (!b.ok)
    {
        return 0;
    }
    if (0 == profile)
    {
        return fullRange ? 5 : 0;
    }
    if (1 == profile)
    {
        return (elFilter && !noResidual) ? ((4 == vdrDepth) ? 7 : 4) : 8;
    }
    return 0;
}

/* the SEI NAL units of an access unit (lock held) */
static gboolean CcScanAccessUnit(const guint8 *d, gsize size, gint64 ms)
{
    gsize pos = 0;
    gboolean any = FALSE;
    while (pos < size)
    {
        gsize start, len;
        if (g_cc_nal_len > 0)
        {
            int k;
            len = 0;
            if (pos + (gsize)g_cc_nal_len > size)
            {
                break;
            }
            for (k = 0; k < g_cc_nal_len; ++k)
            {
                len = (len << 8) | d[pos + k];
            }
            start = pos + (gsize)g_cc_nal_len;
            if (len > size - start)
            {
                break;
            }
            pos = start + len;
        }
        else
        {
            /* Annex B: from the start code to the next one */
            gsize j;
            while (pos + 3 <= size && !(0 == d[pos] && 0 == d[pos + 1] && 1 == d[pos + 2]))
            {
                ++pos;
            }
            if (pos + 3 > size)
            {
                break;
            }
            start = pos + 3;
            for (j = start; j + 3 <= size && !(0 == d[j] && 0 == d[j + 1] && (1 == d[j + 2] || 0 == d[j + 2])); ++j)
            {
            }
            if (j + 3 > size)
            {
                j = size;
            }
            len = j - start;
            pos = j;
        }
        if (264 == g_cc_codec && len > 1 && 6 == (d[start] & 0x1F))
        {
            any |= CcSei(d + start + 1, len - 1, ms);
        }
        else if (265 == g_cc_codec && len > 2 && 39 == ((d[start] >> 1) & 0x3F))
        {
            any |= CcSei(d + start + 2, len - 2, ms);
        }
        else if (265 == g_cc_codec && len > 2 && 62 == ((d[start] >> 1) & 0x3F) &&
                 0 == g_atomic_int_get(&g_bitstream_dv))
        {
            int dv = DvRpuProfile(d + start + 2, len - 2);
            if (dv)
            {
                g_atomic_int_set(&g_bitstream_dv, dv);
                TracksMarkDirty(); /* v_c again */
            }
        }
    }
    return any;
}

/* the current text from start to end: into out when given (sent after the
 * lock is gone), else to stderr */
static void CcSend(GString *out, gint64 start, gint64 end)
{
    gchar *escaped = NULL;
    if ((!g_cc_enabled && !g_cc_stream) || '\0' == g_cc_text[0] || end <= start)
    {
        return;
    }
    escaped = json_escape(g_cc_text);
    if (out)
    {
        g_string_append_printf(out, "{\"PLAYBACK_SUBTITLE\":{\"start\":%lld, \"duration\":%lld, \"text\":\"%s\", \"cc\":1}}\n",
                               (long long)start, (long long)(end - start), escaped);
    }
    else
    {
        fprintf(stderr, "{\"PLAYBACK_SUBTITLE\":{\"start\":%lld, \"duration\":%lld, \"text\":\"%s\", \"cc\":1}}\n",
                (long long)start, (long long)(end - start), escaped);
    }
    g_free(escaped);
}

static void CcResetDecoding(void)
{
    cea608_reset(&g_cc_dec);
    g_cc_dec.changed = 0;
    g_cc_text[0] = '\0';
    g_cc_text_start = -1;
    g_cc_sent_until = -1;
}

/* streaming thread: a pair in PTS order into the queue */
static void CcEnqueue(gint64 ms, guint16 pair)
{
    guint i, lo, hi;
    if (0 == (pair & 0x7f7f))
    {
        return; /* padding: a no-op for the decoder */
    }
    if (g_cc_queued >= CC_QUEUE_MAX)
    {
        return; /* keep what is about to be shown */
    }
    /* after the last pair of the same or an earlier time; one move */
    lo = 0;
    hi = g_cc_queued;
    while (lo < hi)
    {
        guint mid = lo + (hi - lo) / 2;
        if (g_cc_queue[mid].ms > ms)
        {
            hi = mid;
        }
        else
        {
            lo = mid + 1;
        }
    }
    i = lo;
    if (i < g_cc_queued)
    {
        memmove(g_cc_queue + i + 1, g_cc_queue + i, (g_cc_queued - i) * sizeof(CcPair_t));
    }
    g_cc_queue[i].ms = ms;
    g_cc_queue[i].pair = pair;
    ++g_cc_queued;
}

static GstPadProbeReturn CcProbe(GstPad *pad, GstPadProbeInfo *info, gpointer user_data)
{
    (void)pad;
    (void)user_data;
    if (info->type & GST_PAD_PROBE_TYPE_EVENT_BOTH)
    {
        GstEvent *event = GST_PAD_PROBE_INFO_EVENT(info);
        if (GST_EVENT_CAPS == GST_EVENT_TYPE(event))
        {
            GstCaps *caps = NULL;
            gst_event_parse_caps(event, &caps);
            g_mutex_lock(&g_cc_lock);
            CcTakeCaps(caps);
            g_mutex_unlock(&g_cc_lock);
        }
        else if (GST_EVENT_SEGMENT == GST_EVENT_TYPE(event))
        {
            const GstSegment *segment = NULL;
            gst_event_parse_segment(event, &segment);
            g_mutex_lock(&g_cc_lock);
            gst_segment_copy_into(segment, &g_cc_segment);
            g_cc_have_segment = TRUE;
            g_mutex_unlock(&g_cc_lock);
        }
        else if (GST_EVENT_FLUSH_STOP == GST_EVENT_TYPE(event))
        {
            g_mutex_lock(&g_cc_lock);
            g_cc_queued = 0;
            g_cc_horizon = -1;
            g_cc_last_pts = g_cc_last_dts = GST_CLOCK_TIME_NONE;
            g_cc_flushed = TRUE;
            g_mutex_unlock(&g_cc_lock);
        }
        return GST_PAD_PROBE_OK;
    }
    if (info->type & GST_PAD_PROBE_TYPE_BUFFER)
    {
        GstBuffer *buffer = GST_PAD_PROBE_INFO_BUFFER(info);
        GstClockTime pts = GST_BUFFER_PTS(buffer);
        GstClockTime dts = GST_BUFFER_DTS(buffer);
        gpointer state = NULL;
        GstMeta *meta = NULL;
        gint64 ms = -1;
        gboolean had_meta = FALSE;

        g_mutex_lock(&g_cc_lock);
        /* a parser may put the PTS only on the first NAL of an access unit:
         * caption SEIs with the same DTS take its PTS (never the DTS itself,
         * B frames differ) */
        if (GST_CLOCK_TIME_IS_VALID(pts))
        {
            g_cc_last_pts = pts;
            g_cc_last_dts = dts;
        }
        else if (GST_CLOCK_TIME_IS_VALID(dts) && dts == g_cc_last_dts)
        {
            pts = g_cc_last_pts;
        }
        if (GST_CLOCK_TIME_IS_VALID(pts) && g_cc_have_segment)
        {
            guint64 st = gst_segment_to_stream_time(&g_cc_segment, GST_FORMAT_TIME, pts);
            if (GST_CLOCK_TIME_IS_VALID(st))
            {
                ms = (gint64)GST_TIME_AS_MSECONDS(st);
                if (ms > g_cc_horizon)
                {
                    g_cc_horizon = ms;
                }
            }
        }
        while (ms >= 0 && (meta = gst_buffer_iterate_meta_filtered(buffer, &state, GST_VIDEO_CAPTION_META_API_TYPE)))
        {
            GstVideoCaptionMeta *cm = (GstVideoCaptionMeta *)meta;
            guint16 pairs[64];
            int type = -1;
            size_t n, k;
            had_meta = TRUE;
            switch (cm->caption_type)
            {
            case GST_VIDEO_CAPTION_TYPE_CEA608_RAW:
                type = CEA608_PAYLOAD_608_RAW;
                break;
            case GST_VIDEO_CAPTION_TYPE_CEA608_S334_1A:
                type = CEA608_PAYLOAD_608_S334_1A;
                break;
            case GST_VIDEO_CAPTION_TYPE_CEA708_RAW:
                type = CEA608_PAYLOAD_708_RAW;
                break;
            case GST_VIDEO_CAPTION_TYPE_CEA708_CDP:
                type = CEA608_PAYLOAD_708_CDP;
                break;
            default:
                break;
            }
            if (type < 0)
            {
                continue;
            }
            n = cea608_extract_field1(type, cm->data, cm->size, pairs, G_N_ELEMENTS(pairs));
            for (k = 0; k < n; ++k)
            {
                if (pairs[k] & 0x7f7f)
                {
                    if (g_atomic_int_compare_and_exchange(&g_cc_seen, 0, 1))
                    {
                        TracksMarkDirty(); /* the CC1 track appears in s_l */
                    }
                }
                CcEnqueueVideo(ms, pairs[k]);
            }
        }
        /* a stream without captions is not searched for ever: 300 frames
         * (10 s and more) without any, and it stops */
        if (!had_meta && ms >= 0 && g_cc_codec && (g_atomic_int_get(&g_cc_seen) || g_cc_scan_misses < 300))
        {
            GstMapInfo map;
            if (gst_buffer_map(buffer, &map, GST_MAP_READ))
            {
                if (CcScanAccessUnit(map.data, map.size, ms))
                {
                    if (g_atomic_int_compare_and_exchange(&g_cc_seen, 0, 1))
                    {
                        TracksMarkDirty();
                    }
                }
                else
                {
                    ++g_cc_scan_misses;
                }
                gst_buffer_unmap(buffer, &map);
            }
        }
        g_mutex_unlock(&g_cc_lock);
    }
    return GST_PAD_PROBE_OK;
}

void CcDetach(void)
{
    if (g_cc_pad && g_cc_probe)
    {
        gst_pad_remove_probe(g_cc_pad, g_cc_probe);
    }
    g_cc_probe = 0;
    gst_clear_object(&g_cc_pad);
    gst_clear_object(&g_cc_sink);
}

/* the dvb video sink is known: the probe on its sink pad */
void CcAttach(GstElement *sink)
{
    if (!sink || sink == g_cc_sink)
    {
        return;
    }
    CcDetach();
    if (!g_cc_queue)
    {
        g_cc_queue = g_new(CcPair_t, CC_QUEUE_MAX);
    }
    g_cc_pad = gst_element_get_static_pad(sink, "sink");
    if (!g_cc_pad)
    {
        return;
    }
    g_cc_sink = GST_ELEMENT(gst_object_ref(sink));
    g_cc_probe = gst_pad_add_probe(g_cc_pad, (GstPadProbeType)(GST_PAD_PROBE_TYPE_BUFFER | GST_PAD_PROBE_TYPE_EVENT_DOWNSTREAM |
                                   GST_PAD_PROBE_TYPE_EVENT_FLUSH), CcProbe, NULL, NULL);
}

/* a new stream */
void CcReset(void)
{
    CcDetach();
    g_mutex_lock(&g_cc_lock);
    g_cc_queued = 0;
    g_cc_horizon = -1;
    g_cc_have_segment = FALSE;
    g_cc_last_pts = g_cc_last_dts = GST_CLOCK_TIME_NONE;
    g_cc_flushed = FALSE;
    g_mutex_unlock(&g_cc_lock);
    g_atomic_int_set(&g_cc_seen, 0);
    g_atomic_int_set(&g_bitstream_hdr, 0);
    g_atomic_int_set(&g_bitstream_dv, 0);
    g_atomic_int_set(&g_cc_stream_feed, 0);
    g_cc_enabled = FALSE;
    g_cc_stream = FALSE;
    CcResetDecoding();
}

void CcStreamSelect(const gboolean on)
{
    if (on == g_cc_stream)
    {
        return;
    }
    if (!g_cc_queue)
    {
        g_cc_queue = g_new(CcPair_t, CC_QUEUE_MAX);
    }
    /* the queue held the other source's pairs */
    g_mutex_lock(&g_cc_lock);
    g_cc_queued = 0;
    g_atomic_int_set(&g_cc_stream_feed, on ? 1 : 0);
    g_mutex_unlock(&g_cc_lock);
    CcResetDecoding();
    g_cc_stream = on;
}

void CcStreamBuffer(const guint8 *data, gsize size, int payload, gint64 ms)
{
    guint16 pairs[128];
    size_t n, k;
    if (ms < 0 || !data || 0 == size || !g_atomic_int_get(&g_cc_stream_feed))
    {
        return;
    }
    n = cea608_extract_field1(payload, data, size, pairs, G_N_ELEMENTS(pairs));
    g_mutex_lock(&g_cc_lock);
    if (g_cc_queue && g_atomic_int_get(&g_cc_stream_feed))
    {
        for (k = 0; k < n; ++k)
        {
            CcEnqueue(ms, pairs[k]);
        }
        /* without a video probe nothing else says how far the stream is */
        if (!g_cc_pad && ms > g_cc_horizon)
        {
            g_cc_horizon = ms;
        }
    }
    g_mutex_unlock(&g_cc_lock);
}

gboolean CcAvailable(void)
{
    return g_atomic_int_get(&g_cc_seen) ? TRUE : FALSE;
}

void CcEnable(const gboolean on)
{
    if (on && !g_cc_enabled)
    {
        /* decoding starts with the pairs still queued: the sink reads far
         * ahead, what lies before the picture's position the front end
         * drops as past */
        CcResetDecoding();
    }
    g_cc_enabled = on;
}

/* main loop: decode what is safe and send the pieces of the text */
void CcTick(void)
{
    gint64 safe = -1;
    gchar text[CEA608_TEXT_MAX];

    if (!g_cc_queue)
    {
        return;
    }
    g_mutex_lock(&g_cc_lock);
    if (g_cc_flushed)
    {
        g_cc_flushed = FALSE;
        CcResetDecoding();
    }
    if (!g_cc_enabled && !g_cc_stream)
    {
        /* not shown: nothing decoded (the sink may have read the whole
         * file, the captions must still come once CC1 is chosen); only what
         * lies well behind the picture goes, to keep room in the queue */
        gint64 keep = (g_last_pos_ms > CC_EXPIRE_MS) ? g_last_pos_ms - CC_EXPIRE_MS : -1;
        guint drop = 0;
        while (keep >= 0 && drop < g_cc_queued && g_cc_queue[drop].ms < keep)
        {
            ++drop;
        }
        if (drop > 0)
        {
            g_cc_queued -= drop;
            memmove(g_cc_queue, g_cc_queue + drop, g_cc_queued * sizeof(CcPair_t));
        }
        g_mutex_unlock(&g_cc_lock);
        return;
    }
    if (g_cc_horizon >= 0)
    {
        safe = g_cc_horizon - CC_REORDER_MS;
    }
    {
        /* the pairs taken by index, the queue moved once; the pieces sent
         * after the lock is gone: the video sink's streaming thread waits
         * for this lock (CcProbe), and a stderr the front end does not read
         * at once must not stop the picture (8192 queued pairs one by one
         * were also ~0.5 GB of memmove) */
        guint n = 0;
        GString *out = g_string_new(NULL);
        while (safe >= 0 && n < g_cc_queued && g_cc_queue[n].ms <= safe)
        {
            CcPair_t p = g_cc_queue[n++];
            cea608_process_pair(&g_cc_dec, (guint8)(p.pair >> 8), (guint8)(p.pair & 0xff));
            if (g_cc_dec.changed)
            {
                g_cc_dec.changed = 0;
                cea608_build_text(&g_cc_dec, text, sizeof(text));
                if (strcmp(text, g_cc_text))
                {
                    /* the old text ends where the new one starts */
                    CcSend(out, g_cc_sent_until, p.ms);
                    g_strlcpy(g_cc_text, text, sizeof(g_cc_text));
                    g_cc_text_start = p.ms;
                    g_cc_sent_until = p.ms;
                }
            }
        }
        if (n > 0)
        {
            g_cc_queued -= n;
            memmove(g_cc_queue, g_cc_queue + n, g_cc_queued * sizeof(CcPair_t));
        }
        g_mutex_unlock(&g_cc_lock);
        if (out->len > 0)
        {
            fputs(out->str, stderr);
        }
        g_string_free(out, TRUE);
    }

    if (safe < 0 || '\0' == g_cc_text[0])
    {
        return;
    }
    if (safe - g_cc_text_start >= CC_EXPIRE_MS)
    {
        CcSend(NULL, g_cc_sent_until, g_cc_text_start + CC_EXPIRE_MS);
        g_cc_text[0] = '\0';
        g_cc_sent_until = g_cc_text_start + CC_EXPIRE_MS;
        return;
    }
    if (safe - g_cc_sent_until >= CC_PIECE_MS)
    {
        CcSend(NULL, g_cc_sent_until, safe);
        g_cc_sent_until = safe;
    }
}
