/*
 * Tracks: the audio / video / subtitle lists and the current tracks as
 * JSON, the switches, playbin3's stream collection.
 */
#include "backend-internal.h"
#include "cea608.h"
#include "mkvflags.h"

#include <gst/tag/tag.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>

/* enigma2 follows the video of players outside its services here, e.g. for
 * the automatic resolution */
#define EXTERNAL_VIDEO_SOCKET "/var/run/video.socket"

/* the patched hlsdemux of some OE-A images writes the EXT-X-MEDIA language
 * and name of the HLS audio renditions here (servicemp3 reads it too):
 * blocks of index= / lang= / title= lines, each ended by "---" */
#define HLS_AUDIO_META_FILE "/tmp/gsthlsaudiometa.info"

/* when this playback started (TracksReset): an older meta file belongs to
 * another stream */
static time_t g_tracks_start = 0;
/* the dvb video sink's eventGammaChanged (enigma2 sGamma: 0 SDR, 1 HDR,
 * 2 HDR10, 3 HLG), atomic */
static gint g_sink_gamma = 0;


/* Track */
TrackDescription_t *g_audio_tracks = NULL;
TrackDescription_t *g_video_tracks = NULL;
TrackDescription_t *g_subtitle_tracks = NULL;
int g_audio_num = 0;
int g_video_num = 0;
int g_subtitle_num = 0;
int g_audio_idx = -1;
int g_video_idx = -1;
int g_subtitle_idx = -1;


/* free a track list; the lists are rebuilt each time the tracks are read */
static void TracksFree(TrackDescription_t **tracks, int *num)
{
    int i;
    for (i = 0; NULL != *tracks && i < *num; i++)
    {
        g_free((*tracks)[i].Name);
        g_free((*tracks)[i].Encoding);
        g_free((*tracks)[i].Extra);
    }
    g_free(*tracks);
    *tracks = NULL;
    *num = 0;
}

/* track lines last sent to the caller: after playback start the tracks are
 * read again whenever something may have changed, and only what really
 * changed is reported */
enum
{
    TRACK_LINE_A_L = 0,
    TRACK_LINE_A_C,
    TRACK_LINE_S_L,
    TRACK_LINE_S_C,
    TRACK_LINE_V_C,
    TRACK_LINE_NUM
};
static gchar *g_track_lines[TRACK_LINE_NUM];

/* set (from any thread) when a stream, its caps or its tags changed */
static gint g_tracks_dirty = 0;

/* reading the tracks again after the start, for caps that come late
 * (growing ifd:// files, streams without an early ASYNC_DONE) */
static gint64 g_tracks_retry_at = 0;
static gint64 g_tracks_retry_step = 0;

/* audio streams the player knows of, with or without caps yet, and since
 * when the list misses some: the first a_l waits (up to 2 s) until every
 * stream can be described, so the caller does not get a list with a hole
 * (TS with MP2 + AC-3: the AC-3 parser is often first) */
static int g_audio_total = 0;
static gint64 g_audio_partial_since = 0;
static int g_subtitle_total = 0;
static gint64 g_subtitle_partial_since = 0;
/* playbin3: the video track has no size yet (the collection's caps
 * before the parser saw a frame, MPEG-PS) */
static gint64 g_video_partial_since = 0;

/* what the video sink reported (eventSizeChanged, ...): caps read again later
 * must not undo it */
static struct
{
    int width;
    int height;
    unsigned int frame_rate;
    int progressive;
} g_video_sink_inf = { 0, 0, 0, -1 };

static TrackDescription_t* ReportCurrentTrack(const char type, gboolean force);

static TrackDescription_t* GetVideoTrackForUpdate(void)
{
    /* the list skips streams without caps, g_video_idx is the playbin index */
    int i;
    for (i = 0; g_video_tracks && i < g_video_num; ++i)
    {
        if (g_video_tracks[i].Id == g_video_idx)
        {
            return &g_video_tracks[i];
        }
    }
    return NULL;
}

void UpdateVideoTrackInf_1(G_GNUC_UNUSED const int aspect, const int width, const int height)
{
    TrackDescription_t *pVidTrack = GetVideoTrackForUpdate();
    g_video_sink_inf.width = width;
    g_video_sink_inf.height = height;
    GsubSetVideoSize(width, height);
    if(pVidTrack)
    {
        pVidTrack->width = width;
        pVidTrack->height = height;
        ReportCurrentTrack('v', FALSE);
    }
}

void UpdateVideoTrackInf_2(const unsigned int framerate)
{
    TrackDescription_t *pVidTrack = GetVideoTrackForUpdate();
    const unsigned int prev = g_video_sink_inf.frame_rate;
    g_video_sink_inf.frame_rate = framerate;
    /* only where the caps gave none (or it came from the sink before): the
     * decoder's guess for MPEG-4 ASP in AVI is 24 / 50 fps for a 25 fps
     * file - exteplayer3 gives the container's rate */
    if(pVidTrack && (0 == pVidTrack->frame_rate || prev == pVidTrack->frame_rate))
    {
        pVidTrack->frame_rate = framerate;
        ReportCurrentTrack('v', FALSE);
    }
}

void UpdateVideoTrackInf_3(const unsigned int progressive)
{
    TrackDescription_t *pVidTrack = GetVideoTrackForUpdate();
    g_video_sink_inf.progressive = (int)progressive;
    if(pVidTrack)
    {
        pVidTrack->progressive = (int)progressive;
        ReportCurrentTrack('v', FALSE);
    }
}

/* a switch asked for while the pipeline was not settled in PLAYING:
 * applied on the next PLAYING (TracksApplyDeferred), -2 = none; for the
 * text also -1 = off */
static int g_audio_switch_deferred = -2;
static int g_text_switch_deferred = -2;
/* -i <n>: a position in a_l, taken once the list is known (-1 = none) */
static int g_audio_wanted_pos = -1;

void TracksMarkDirty(void)
{
    /* one wake-up per batch of changes; the main loop reads the tracks */
    if (g_atomic_int_compare_and_exchange(&g_tracks_dirty, 0, 1) && g_gst_playbin)
    {
        gst_element_post_message(g_gst_playbin,
            gst_message_new_application(GST_OBJECT(g_gst_playbin), gst_structure_new_empty("e2i-tracks")));
    }
}

static void TracksCapsNotify(G_GNUC_UNUSED GObject *pad, G_GNUC_UNUSED GParamSpec *pspec, G_GNUC_UNUSED gpointer data)
{
    TracksMarkDirty();
}

/* read the tracks again whenever a stream gets caps: late ones (growing
 * file) and new ones (resolution switch). notify::caps comes after the pad
 * stored them, so the refresh it triggers finds them. Main thread only. */
static void TracksWatchCaps(GstPad *pad)
{
    if (pad && !g_object_get_data(G_OBJECT(pad), "e2i-caps-watch"))
    {
        g_object_set_data(G_OBJECT(pad), "e2i-caps-watch", GINT_TO_POINTER(1));
        g_signal_connect(pad, "notify::caps", G_CALLBACK(TracksCapsNotify), NULL);
    }
}

/* fps * 1000 as the dvb sinks report it (30000/1001 -> 29970) */
guint TracksFrameRate(const GstStructure *str)
{
    gint num = 0;
    gint denom = 0;
    if (gst_structure_get_fraction(str, "framerate", &num, &denom) && num > 0 && denom > 0)
    {
        return (guint)((num * 1000LL + denom / 2) / denom);
    }
    return 0;
}

/* --- the track details exteplayer3 v188 reports, from caps and tags --- */

/* E-AC-3 with an AC-3 core: ac3parse tags it "AC-3 (ATSC A/52)" (its first
 * frame), the caps (gst-backend.c Ac3ParseCapsProbe) say E-AC-3 */
static gboolean Eac3TaggedAc3(const GstStructure *s, const gchar *codec)
{
    return (s && codec && gst_structure_has_name(s, "audio/x-eac3") && strstr(codec, "AC-3") &&
            !strstr(codec, "E-AC-3")) ? TRUE : FALSE;
}

static gchar *TagString(GstTagList *tags, const gchar *tag)
{
    gchar *v = NULL;
    if (tags && gst_tag_list_get_string(tags, tag, &v))
    {
        return v;
    }
    return NULL;
}

/* only the nominal bitrate: the parsers post the running one every few
 * frames, every track line would be sent again each time */
static guint TagBitrate(GstTagList *tags)
{
    guint br = 0;
    if (tags)
    {
        gst_tag_list_get_uint(tags, GST_TAG_NOMINAL_BITRATE, &br);
    }
    return br;
}

/* the names exteplayer3 gives (Codec2AudioDescription) */
static const gchar *AudioDescription(const GstStructure *s)
{
    const gchar *name = s ? gst_structure_get_name(s) : "";
    const gchar *profile = s ? gst_structure_get_string(s, "profile") : NULL;
    gint v = 0;
    if (!strcmp(name, "audio/x-ac3")) return "Dolby Digital";
    if (!strcmp(name, "audio/x-eac3")) return "Dolby Digital +";
    if (!strcmp(name, "audio/x-true-hd")) return "Dolby TrueHD";
    if (!strcmp(name, "audio/x-ac4")) return "AC-4";
    if (!strcmp(name, "audio/x-dts")) return "DTS";
    if (!strcmp(name, "audio/x-opus")) return "Opus";
    if (!strcmp(name, "audio/x-vorbis")) return "Vorbis";
    if (!strcmp(name, "audio/x-flac")) return "FLAC";
    if (!strcmp(name, "audio/x-alac")) return "ALAC";
    if (!strcmp(name, "audio/x-lpcm") || !strcmp(name, "audio/x-private1-lpcm") || !strcmp(name, "audio/x-private-ts-lpcm")) return "LPCM";
    if (!strcmp(name, "audio/x-raw")) return "PCM";
    if (!strcmp(name, "audio/x-alaw")) return "A-law";
    if (!strcmp(name, "audio/x-mulaw")) return "mu-law";
    if (!strcmp(name, "audio/AMR")) return "AMR";
    if (!strcmp(name, "audio/AMR-WB")) return "AMR-WB";
    if (!strcmp(name, "audio/x-wma"))
    {
        gst_structure_get_int(s, "wmaversion", &v);
        return (3 == v) ? "WMA Pro" : (4 == v) ? "WMA Lossless" : "WMA";
    }
    if (!strcmp(name, "audio/mpeg"))
    {
        gst_structure_get_int(s, "mpegversion", &v);
        if (1 == v)
        {
            gint layer = 0;
            gst_structure_get_int(s, "layer", &layer);
            return (1 == layer) ? "MPEG Layer I" : (2 == layer) ? "MP2" : "MP3";
        }
        if (profile && !strcmp(profile, "lc")) return "AAC-LC";
        if (profile && !strcmp(profile, "he-aac-v2")) return "HE-AAC v2";
        if (profile && (!strcmp(profile, "he-aac") || !strcmp(profile, "he-aac-v1"))) return "HE-AAC";
        return "AAC";
    }
    return "";
}

/* a sink that takes decoded audio (not the dvb sinks) sees audio/x-raw: the
 * codec is then only in the tag (pbutils description) */
static const gchar *AudioDescriptionFromTag(const gchar *codec)
{
    if (!codec || !*codec) return NULL;
    if (strstr(codec, "PCM") || strstr(codec, "Raw")) return NULL;
    if (strstr(codec, "E-AC-3") || strstr(codec, "E-AC3")) return "Dolby Digital +";
    if (strstr(codec, "AC-3") || strstr(codec, "A/52")) return "Dolby Digital";
    if (strstr(codec, "TrueHD")) return "Dolby TrueHD";
    if (strstr(codec, "DTS")) return "DTS";
    if (strstr(codec, "Layer 2") || strstr(codec, "MP2")) return "MP2";
    if (strstr(codec, "Layer 3") || strstr(codec, "MP3")) return "MP3";
    if (strstr(codec, "AAC")) return "AAC";
    if (strstr(codec, "Opus")) return "Opus";
    if (strstr(codec, "Vorbis")) return "Vorbis";
    if (strstr(codec, "FLAC")) return "FLAC";
    if (strstr(codec, "WMA") || strstr(codec, "Windows Media")) return "WMA";
    return codec;
}

static const gchar *ChannelLayout(gint channels)
{
    switch (channels)
    {
    case 1: return "mono";
    case 2: return "stereo";
    case 3: return "2.1";
    case 6: return "5.1";
    case 8: return "7.1";
    default: return "";
    }
}

/* ",\"c\":..,\"d\":..,\"t\":..,\"sr\":..,\"br\":..,\"cl\":..,\"bps\":.." */
/* idx: the playbin audio stream (what its frames said, audioinfo.c), -1 none;
 * hlsTitle: the rendition name from the HLS audio meta file, NULL none */
static gchar *AudioExtra(const GstStructure *s, GstTagList *tags, int idx, const gchar *hlsTitle)
{
    gint channels = 0;
    gint rate = 0;
    gint bps = 0;
    const gchar *format = s ? gst_structure_get_string(s, "format") : NULL;
    g_autofree gchar *title = (hlsTitle && *hlsTitle) ? g_strdup(hlsTitle) : TagString(tags, GST_TAG_TITLE);
    g_autofree gchar *codec = TagString(tags, GST_TAG_AUDIO_CODEC);
    const gchar *desc = AudioDescription(s);
    const gchar *tagDesc = NULL;
    gboolean decoded = FALSE;
    g_autofree gchar *et = json_escape(title ? title : "");
    g_autofree gchar *ed = NULL;
    if (s && !strcmp(gst_structure_get_name(s), "audio/x-raw") && NULL != (tagDesc = AudioDescriptionFromTag(codec)))
    {
        /* decoded by playbin: the codec from the tag, the sample format
         * is the decoder's, not the stream's */
        desc = tagDesc;
        decoded = TRUE;
    }
    else if (!s && NULL != (tagDesc = AudioDescriptionFromTag(codec)))
    {
        desc = tagDesc;
    }
    ed = json_escape(desc);
    if (s)
    {
        gst_structure_get_int(s, "channels", &channels);
        gst_structure_get_int(s, "rate", &rate);
        if (!gst_structure_get_int(s, "depth", &bps))
        {
            gst_structure_get_int(s, "width", &bps);
        }
        if (format && (format[0] == 'S' || format[0] == 'U' || format[0] == 'F'))
        {
            /* S16LE, S24_32BE, F32LE, ... */
            bps = (int)strtol(format + 1, NULL, 10); /* the leading digits */
        }
        if (decoded)
        {
            bps = 0;
        }
        if (0 == channels && !strcmp(gst_structure_get_name(s), "audio/mpeg"))
        {
            channels = (gint)AudioInfoAacChannels(s);
        }
    }
    if (!decoded)
    {
        /* Atmos, the DTS profile, the channels behind a 5.1 core; DVD LPCM
         * channels / rate / bits from its header */
        const char *aiDesc = NULL;
        guint aiChannels = 0, aiRate = 0, aiBits = 0;
        AudioInfoGet(idx, &aiDesc, &aiChannels, &aiRate, &aiBits);
        if (aiDesc)
        {
            g_free(ed);
            ed = json_escape(aiDesc);
        }
        if ((gint)aiChannels > channels)
        {
            channels = (gint)aiChannels;
        }
        if (0 == rate && aiRate)
        {
            rate = (gint)aiRate;
        }
        if (0 == bps && aiBits)
        {
            bps = (gint)aiBits;
        }
    }
    return g_strdup_printf(",\"c\":%d,\"d\":\"%s\",\"t\":\"%s\",\"sr\":%d,\"br\":%u,\"cl\":\"%s\",\"bps\":%d",
                           channels, ed, et, rate, TagBitrate(tags), ChannelLayout(channels), bps);
}

/* colorimetry "range:matrix:transfer:primaries" (numbers) or a name:
 * transfer 14 SMPTE 2084 (PQ), 15 ARIB STD-B67 (HLG), 11/13 BT.2020;
 * primaries 7 BT.2020, 1 BT.709 */
static void Colorimetry(const gchar *c, int *hdr, const gchar **primaries, const gchar **transfer)
{
    int range = 0, matrix = 0, tf = 0, prim = 0;
    *hdr = 0;
    *primaries = "";
    *transfer = "";
    if (!c)
    {
        return;
    }
    if (!strcmp(c, "bt2100-pq")) { *hdr = 1; *primaries = "bt2020"; *transfer = "smpte2084"; return; }
    if (!strcmp(c, "bt2100-hlg")) { *hdr = 2; *primaries = "bt2020"; *transfer = "arib-std-b67"; return; }
    if (!strcmp(c, "bt2020") || !strcmp(c, "bt2020-10")) { *hdr = 3; *primaries = "bt2020"; *transfer = "bt2020-10"; return; }
    if (!strcmp(c, "bt709")) { *primaries = "bt709"; *transfer = "bt709"; return; }
    if (!strcmp(c, "bt601")) { *primaries = "smpte170m"; *transfer = "smpte170m"; return; }
    if (4 == sscanf(c, "%d:%d:%d:%d", &range, &matrix, &tf, &prim))
    {
        if (14 == tf) { *hdr = 1; *transfer = "smpte2084"; }
        else if (15 == tf) { *hdr = 2; *transfer = "arib-std-b67"; }
        else if (11 == tf || 13 == tf) { *hdr = 3; *transfer = (11 == tf) ? "bt2020-12" : "bt2020-10"; }
        else if (5 == tf) { *transfer = "bt709"; }
        *primaries = (7 == prim) ? "bt2020" : (1 == prim) ? "bt709" : "";
    }
}

/* ",\"an\":..,\"ad\":..,\"hdr\":..,\"pr\":..,\"bd\":..,\"br\":..,\"dv\":..,\"cr\":..,\"tc\":.." */
static gchar *VideoExtra(const GstStructure *s, GstTagList *tags)
{
    gint parN = 0, parD = 0;
    int hdr = 0;
    int bd = 0;
    const gchar *primaries = "";
    const gchar *transfer = "";
    const gchar *profile = s ? gst_structure_get_string(s, "profile") : NULL;
    const gchar *level = s ? gst_structure_get_string(s, "level") : NULL;
    g_autofree gchar *pr = NULL;
    g_autofree gchar *epr = NULL;
    if (s)
    {
        gst_structure_get_fraction(s, "pixel-aspect-ratio", &parN, &parD);
        Colorimetry(gst_structure_get_string(s, "colorimetry"), &hdr, &primaries, &transfer);
        /* the caps name neither PQ nor HLG (0, or 3: only BT.2020): the SEI
         * of the stream (closedcaptions.c) and the decoder know more. HLG is
         * often sent with the BT.2020 transfer in the VUI and HLG only in the
         * SEI "alternative transfer characteristics": before the mastering
         * display data, which HLG may have as well */
        if ((0 == hdr || 3 == hdr) && 2 == g_atomic_int_get(&g_bitstream_hdr))
        {
            hdr = 2;
            primaries = "bt2020";
            transfer = "arib-std-b67";
        }
        /* mastering display / content light level in the caps (h265parse,
         * matroska) are HDR10 metadata even when colorimetry says less
         * (OpenViX caps_hdr_value) */
        if ((0 == hdr || 3 == hdr) &&
            (gst_structure_has_field(s, "mastering-display-info") || gst_structure_has_field(s, "content-light-level")))
        {
            hdr = 1;
            primaries = "bt2020";
            transfer = "smpte2084";
        }
        /* the same data in the SEI (HEVC without a parser in front of the
         * sink) */
        if ((0 == hdr || 3 == hdr) && 1 == g_atomic_int_get(&g_bitstream_hdr))
        {
            hdr = 1;
            primaries = "bt2020";
            transfer = "smpte2084";
        }
        /* neither: what the dvb video sink's decoder reported
         * (eventGammaChanged, enigma2 sGamma 1 HDR, 2 HDR10, 3 HLG); 1 says
         * no more than the BT.2020 of the caps */
        if ((0 == hdr && g_atomic_int_get(&g_sink_gamma) > 0) ||
            (3 == hdr && g_atomic_int_get(&g_sink_gamma) > 1))
        {
            int gamma = g_atomic_int_get(&g_sink_gamma);
            hdr = (2 == gamma) ? 1 : (3 == gamma) ? 2 : 3;
            primaries = "bt2020";
            transfer = (1 == hdr) ? "smpte2084" : (2 == hdr) ? "arib-std-b67" : "";
        }
        if (!gst_structure_get_int(s, "bit-depth-luma", &bd) && profile)
        {
            /* main-10, high-10, main-12, ... */
            bd = strstr(profile, "12") ? 12 : strstr(profile, "10") ? 10 : 8;
        }
        /* no profile in the caps (VP9 of Matroska / WebM without a parser):
         * PQ and HLG are 10 bit at least */
        if (0 == bd && (1 == hdr || 2 == hdr))
        {
            bd = 10;
        }
    }
    pr = (profile && level) ? g_strdup_printf("%s@%s", profile, level) : g_strdup(profile ? profile : "");
    epr = json_escape(pr);
    return g_strdup_printf(",\"an\":%d,\"ad\":%d,\"hdr\":%d,\"pr\":\"%s\",\"bd\":%d,\"br\":%u,\"dv\":%d,\"cr\":\"%s\",\"tc\":\"%s\"",
                           parN, parD, hdr, epr, bd, TagBitrate(tags), g_atomic_int_get(&g_bitstream_dv), primaries, transfer);
}

/* the forced flags of the subtitle tracks of a local MKV (mkvflags.c) */
#define SUB_FORCED_MAX 64
static guint8 g_sub_forced[SUB_FORCED_MAX];
static int g_sub_forced_num = 0;

void TracksForcedFromFile(const char *path)
{
    int n = -1;
    g_sub_forced_num = 0;
    if (path)
    {
        g_autofree gchar *low = g_ascii_strdown(path, -1);
        if (g_str_has_suffix(low, ".mkv") || g_str_has_suffix(low, ".mka") || g_str_has_suffix(low, ".mks") ||
            g_str_has_suffix(low, ".webm"))
        {
            n = MkvSubtitleForcedFile(path, g_sub_forced, SUB_FORCED_MAX);
        }
    }
    g_sub_forced_num = n > 0 ? n : 0;
}

/* ",\"f\":..,\"t\":..": GStreamer has no forced flag of its own - from the
 * MKV file; idx: the subtitle track in stream order */
static gchar *SubtitleExtra(GstTagList *tags, int idx)
{
    g_autofree gchar *title = TagString(tags, GST_TAG_TITLE);
    g_autofree gchar *et = json_escape(title ? title : "");
    int forced = (idx >= 0 && idx < g_sub_forced_num) ? g_sub_forced[idx] : 0;
    return g_strdup_printf(",\"f\":%d,\"t\":\"%s\"", forced, et);
}

/* the dvb video sink reported the gamma of the decoded picture */
void TracksSetSinkGamma(int gamma)
{
    if (gamma < 0)
    {
        gamma = 0;
    }
    if (g_atomic_int_get(&g_sink_gamma) != gamma)
    {
        g_atomic_int_set(&g_sink_gamma, gamma);
        TracksMarkDirty(); /* v_c again */
    }
}

/* --- subtitle formats: exteplayer3's names, the text of a buffer --- */

/* WebVTT in Matroska / WebM: matroskademux (up to 1.28 at least) has no
 * caps of its own for it and gives application/x-subtitle-unknown - 1.28
 * without the codec id (older ones with it). The text subtitle Matroska
 * streams it knows all have caps of their own, so an unknown one without the
 * id is taken as WebVTT (SubtitleText drops a payload that is no UTF-8 text) */
static gboolean IsMatroskaWebVtt(const GstStructure *s)
{
    const gchar *id = s ? gst_structure_get_string(s, "codec-id") : NULL;
    return (s && gst_structure_has_name(s, "application/x-subtitle-unknown") &&
            (!id || !strcmp(id, "D_WEBVTT/SUBTITLES") || !strcmp(id, "S_TEXT/WEBVTT"))) ? TRUE : FALSE;
}

static gboolean IsAssCaps(const gchar *name)
{
    return (!strcmp(name, "application/x-ssa") || !strcmp(name, "application/x-ass") ||
            !strcmp(name, "text/x-ssa") || !strcmp(name, "text/x-ass")) ? TRUE : FALSE;
}

static gboolean IsVttCaps(const GstStructure *s)
{
    const gchar *name = gst_structure_get_name(s);
    return (!strcmp(name, "text/vtt") || !strcmp(name, "text/x-webvtt") ||
            !strcmp(name, "application/x-subtitle-vtt") || IsMatroskaWebVtt(s) ||
            gst_structure_has_field(s, "gst2-webvtt")) ? TRUE : FALSE;
}

/*
 * The name exteplayer3 gives a subtitle track (Codec2Encoding: S_TEXT/SUBRIP,
 * S_TEXT/ASS, S_TEXT/WEBVTT, S_TEXT/MOV, S_TEXT/EIA608, S_GRAPHIC/PGS, ...).
 * s: the caps the demuxer gave the stream (before a parser turned them into
 * text/x-raw), demux: the demuxer's factory, codec: the subtitle codec tag.
 * NULL: unknown, the caps / tag name stays.
 */
static const gchar *SubtitleEncoding(const GstStructure *s, const gchar *demux, const gchar *codec)
{
    const gchar *name = s ? gst_structure_get_name(s) : "";
    if (!strcmp(name, "closedcaption/x-cea-608") || (s && gst_structure_has_field(s, "gst2-cea608"))) return "S_TEXT/EIA608";
    if (IsAssCaps(name)) return "S_TEXT/ASS";
    if (s && IsVttCaps(s)) return "S_TEXT/WEBVTT";
    if (!strcmp(name, "subpicture/x-pgs")) return "S_GRAPHIC/PGS";
    if (!strcmp(name, "subpicture/x-dvb")) return "S_GRAPHIC/DVB";
    if (!strcmp(name, "subpicture/x-xsub")) return "S_GRAPHIC/XSUB";
    if (!strcmp(name, "subpicture/x-dvd") || !strcmp(name, "video/x-dvd-subpicture")) return "S_GRAPHIC/VOBSUB";
    if (codec && *codec)
    {
        if (strstr(codec, "WebVTT") || strstr(codec, "WEBVTT")) return "S_TEXT/WEBVTT";
        if (strstr(codec, "SubStation") || strstr(codec, "SSA") || strstr(codec, "ASS")) return "S_TEXT/ASS";
        if (strstr(codec, "3GPP") || strstr(codec, "imed text") || strstr(codec, "tx3g")) return "S_TEXT/MOV";
        if (strstr(codec, "608")) return "S_TEXT/EIA608";
        if (strstr(codec, "PGS") || strstr(codec, "HDMV")) return "S_GRAPHIC/PGS";
        if (strstr(codec, "DVB")) return "S_GRAPHIC/DVB";
        if (strstr(codec, "SubRip") || strstr(codec, "SRT")) return "S_TEXT/SUBRIP";
    }
    if (!strcmp(name, "text/x-raw") || !strcmp(name, "text/plain") || !strcmp(name, "text/x-plain") ||
        !strcmp(name, "text/x-pango-markup"))
    {
        /* qtdemux turns 3GPP timed text (tx3g) into plain text itself;
         * Matroska S_TEXT/UTF8 is SubRip for FFmpeg */
        return (demux && (!strcmp(demux, "qtdemux") || !strcmp(demux, "qtdemux2"))) ? "S_TEXT/MOV" : "S_TEXT/SUBRIP";
    }
    return NULL;
}

/* the element a pad belongs to, NULL for the internal pad of a ghost pad */
static GstElement *PadElement(GstPad *pad)
{
    GstObject *parent = gst_pad_get_parent(pad);
    if (parent && !GST_IS_ELEMENT(parent))
    {
        gst_object_unref(parent);
        parent = NULL;
    }
    return parent ? GST_ELEMENT(parent) : NULL;
}

/*
 * Up from playbin's text pad (the selector input) to the demuxer the stream
 * comes from: its caps there (application/x-ssa, the codec id of a stream
 * matroskademux does not know, ...) and its factory name. A parser
 * (ssaparse, subparse) has made text/x-raw of it by the selector.
 * NULL when no demuxer is found.
 */
static GstCaps *SubtitleSourceCaps(GstPad *textPad, gchar **demux)
{
    GstCaps *found = NULL;
    GstPad *cur = gst_pad_get_peer(textPad);
    int depth;
    *demux = NULL;
    for (depth = 0; cur && depth < 32; ++depth)
    {
        GstPad *next = NULL;
        GstElement *el = NULL;
        GstCaps *caps = NULL;
        if (GST_IS_GHOST_PAD(cur))
        {
            /* a bin's source pad: into the bin */
            next = gst_ghost_pad_get_target(GST_GHOST_PAD(cur));
            gst_object_unref(cur);
            cur = next;
            continue;
        }
        el = PadElement(cur);
        if (!el)
        {
            /* the internal pad of a bin's sink ghost pad: on to what feeds
             * the bin */
            GstObject *ghost = gst_pad_get_parent(cur);
            if (ghost && GST_IS_PAD(ghost))
            {
                next = gst_pad_get_peer(GST_PAD(ghost));
            }
            if (ghost)
            {
                gst_object_unref(ghost);
            }
            gst_object_unref(cur);
            cur = next;
            continue;
        }
        caps = gst_pad_get_current_caps(cur);
        if (caps && gst_caps_get_size(caps) > 0)
        {
            if (found)
            {
                gst_caps_unref(found);
            }
            found = gst_caps_ref(caps);
        }
        if (caps)
        {
            gst_caps_unref(caps);
        }
        {
            const gchar *klass = gst_element_class_get_metadata(GST_ELEMENT_GET_CLASS(el), GST_ELEMENT_METADATA_KLASS);
            if (klass && strstr(klass, "Demux"))
            {
                GstElementFactory *f = gst_element_get_factory(el);
                *demux = g_strdup(f ? gst_plugin_feature_get_name(GST_PLUGIN_FEATURE(f)) : "");
                gst_object_unref(el);
                break;
            }
        }
        gst_object_unref(el);
        /* through the element: its sink pad that feeds this source pad */
        {
            GstIterator *it = gst_pad_iterate_internal_links(cur);
            GValue v = G_VALUE_INIT;
            if (it && GST_ITERATOR_OK == gst_iterator_next(it, &v))
            {
                GstPad *sink = GST_PAD(g_value_get_object(&v));
                next = sink ? gst_pad_get_peer(sink) : NULL;
                g_value_unset(&v);
            }
            if (it)
            {
                gst_iterator_free(it);
            }
        }
        gst_object_unref(cur);
        cur = next;
    }
    if (cur)
    {
        gst_object_unref(cur);
    }
    if (!*demux && found)
    {
        /* no demuxer (an external file through subparse): the caps up
         * there say nothing of the format */
        gst_caps_unref(found);
        found = NULL;
    }
    return found;
}

/* the CEA-608 payload of a closedcaption/x-cea-608 stream, -1 not one */
int SubtitleCcPayload(const GstStructure *s)
{
    const gchar *format = NULL;
    if (s && gst_structure_has_field(s, "gst2-cea608"))
    {
        /* as text/x-raw (SubPadCaps in gst-backend.c) */
        format = gst_structure_get_string(s, "gst2-cea608");
        return (format && !strcmp(format, "raw")) ? CEA608_PAYLOAD_608_RAW : CEA608_PAYLOAD_608_S334_1A;
    }
    if (!s || !gst_structure_has_name(s, "closedcaption/x-cea-608"))
    {
        return -1;
    }
    format = gst_structure_get_string(s, "format");
    return (format && !strcmp(format, "raw")) ? CEA608_PAYLOAD_608_RAW : CEA608_PAYLOAD_608_S334_1A;
}

/* ASS / SSA: the text field of a Matroska block ("ReadOrder,Layer,Style,
 * Name,MarginL,MarginR,MarginV,Effect,Text") or of a "Dialogue:" line, the
 * override blocks {...} removed, \N a new line, \n / \h a space */
static gchar *AssText(const gchar *in)
{
    const gchar *text = in ? in : "";
    const gchar *p = text;
    int fields = 8;
    GString *out = g_string_new(NULL);
    if (g_str_has_prefix(p, "Dialogue:"))
    {
        /* Layer,Start,End,Style,Name,MarginL,MarginR,MarginV,Effect,Text */
        p += 9;
        fields = 9;
    }
    while (fields > 0 && *p)
    {
        if (',' == *p)
        {
            --fields;
        }
        ++p;
    }
    if (fields > 0)
    {
        p = text; /* not a dialogue line: the text as it is */
    }
    while (*p)
    {
        if ('{' == *p && strchr(p, '}'))
        {
            p = strchr(p, '}') + 1;
        }
        else if ('\\' == p[0] && 'N' == p[1])
        {
            /* no blank before the new line */
            while (out->len > 0 && ' ' == out->str[out->len - 1])
            {
                g_string_truncate(out, out->len - 1);
            }
            g_string_append_c(out, '\n');
            p += 2;
        }
        else if ('\\' == p[0] && ('n' == p[1] || 'h' == p[1]))
        {
            g_string_append_c(out, ' ');
            p += 2;
        }
        else if ('\r' == *p || ('\n' == *p && '\0' == p[1]))
        {
            ++p;
        }
        else
        {
            g_string_append_c(out, *p++);
        }
    }
    return g_string_free(out, FALSE);
}

/* a WebVTT cue payload: <i> / <b> / <u> stay (as in SubRip), the other tags
 * (voice, class, karaoke times) go, the common entities are decoded */
static gchar *VttText(const gchar *in)
{
    static const struct { const char *ent; const char *rep; } ents[] =
    {
        { "&amp;", "&" }, { "&lt;", "<" }, { "&gt;", ">" }, { "&nbsp;", " " }, { "&lrm;", "" }, { "&rlm;", "" }
    };
    const gchar *p = in;
    GString *out = g_string_new(NULL);
    while (*p)
    {
        if ('<' == *p && strchr(p, '>'))
        {
            const gchar *end = strchr(p, '>');
            gsize len = (gsize)(end - p) + 1;
            if ((3 == len || 4 == len) && strchr("ibu", ('/' == p[1]) ? p[2] : p[1]))
            {
                g_string_append_len(out, p, (gssize)len);
            }
            p = end + 1;
        }
        else if ('&' == *p)
        {
            gsize k;
            for (k = 0; k < G_N_ELEMENTS(ents); ++k)
            {
                if (g_str_has_prefix(p, ents[k].ent))
                {
                    break;
                }
            }
            if (k < G_N_ELEMENTS(ents))
            {
                g_string_append(out, ents[k].rep);
                p += strlen(ents[k].ent);
            }
            else
            {
                g_string_append_c(out, *p++);
            }
        }
        else if ('\r' == *p)
        {
            ++p;
        }
        else
        {
            g_string_append_c(out, *p++);
        }
    }
    while (out->len > 0 && '\n' == out->str[out->len - 1])
    {
        g_string_truncate(out, out->len - 1);
    }
    return g_string_free(out, FALSE);
}

/* the text of a subtitle buffer for PLAYBACK_SUBTITLE (NULL: no text, a
 * picture subtitle or a caption stream) */
gchar *SubtitleText(const GstStructure *s, const guint8 *data, gsize size)
{
    const gchar *name = s ? gst_structure_get_name(s) : "text/x-raw";
    g_autofree gchar *raw = NULL;
    if (s && IsVttCaps(s))
    {
        if (gst_structure_has_name(s, "application/x-subtitle-unknown") &&
            !g_utf8_validate((const gchar *)data, (gssize)size, NULL))
        {
            /* an unknown Matroska subtitle codec that is no text */
            return NULL;
        }
        raw = g_strndup((const gchar *)data, size);
        return VttText(raw);
    }
    if (IsAssCaps(name))
    {
        raw = g_strndup((const gchar *)data, size);
        return AssText(raw);
    }
    if (g_str_has_prefix(name, "text/"))
    {
        return g_strndup((const gchar *)data, size);
    }
    return NULL;
}

static void TracksStreamsChangedCallback(G_GNUC_UNUSED GstElement *playbin, G_GNUC_UNUSED gpointer data)
{
    TracksMarkDirty();
}

static void TracksTagsChangedCallback(G_GNUC_UNUSED GstElement *playbin, G_GNUC_UNUSED gint stream,
                                      G_GNUC_UNUSED gpointer data)
{
    TracksMarkDirty();
}

void TracksConnectPlaybin(GstElement *playbin)
{
    g_signal_connect(playbin, "audio-changed", G_CALLBACK(TracksStreamsChangedCallback), NULL);
    g_signal_connect(playbin, "video-changed", G_CALLBACK(TracksStreamsChangedCallback), NULL);
    g_signal_connect(playbin, "text-changed", G_CALLBACK(TracksStreamsChangedCallback), NULL);
    g_signal_connect(playbin, "audio-tags-changed", G_CALLBACK(TracksTagsChangedCallback), NULL);
    g_signal_connect(playbin, "video-tags-changed", G_CALLBACK(TracksTagsChangedCallback), NULL);
    g_signal_connect(playbin, "text-tags-changed", G_CALLBACK(TracksTagsChangedCallback), NULL);
}

void TracksReset(void)
{
    AudioInfoReset();
    g_audio_switch_deferred = -2;
    g_text_switch_deferred = -2;
    g_sub_forced_num = 0;
    int i;
    for (i = 0; i < TRACK_LINE_NUM; ++i)
    {
        g_clear_pointer(&g_track_lines[i], g_free);
    }
    /* the lists of the stream before: with them still there, the first
     * refresh of a restarted stream took the default track instead of the
     * chosen one (g_audio_idx / g_subtitle_idx are kept for it) */
    TracksFree(&g_audio_tracks, &g_audio_num);
    TracksFree(&g_subtitle_tracks, &g_subtitle_num);
    TracksFree(&g_video_tracks, &g_video_num);
    g_atomic_int_set(&g_tracks_dirty, 0);
    g_tracks_retry_at = 0;
    g_tracks_retry_step = 0;
    g_audio_total = 0;
    g_audio_partial_since = 0;
    g_subtitle_total = 0;
    g_subtitle_partial_since = 0;
    g_video_partial_since = 0;
    g_video_sink_inf.width = 0;
    g_video_sink_inf.height = 0;
    g_video_sink_inf.frame_rate = 0;
    g_video_sink_inf.progressive = -1;
    g_tracks_start = time(NULL);
    g_atomic_int_set(&g_sink_gamma, 0);
    Pb3Reset();
}

/* the HLS audio meta file (HLS_AUDIO_META_FILE) when it belongs to this
 * playback: an http(s) .m3u8 and the file written since the start */
static gchar *HlsAudioMetaLoad(void)
{
    g_autofree gchar *uri = NULL;
    g_autofree gchar *lower = NULL;
    gchar *contents = NULL;
    struct stat st;
    if (!g_gst_playbin || !isPlaybin())
    {
        return NULL;
    }
    g_object_get(g_gst_playbin, "uri", &uri, NULL);
    if (!uri || !(g_str_has_prefix(uri, "http://") || g_str_has_prefix(uri, "https://")))
    {
        return NULL;
    }
    lower = g_ascii_strdown(uri, -1);
    if (!strstr(lower, ".m3u8"))
    {
        return NULL;
    }
    if (0 != stat(HLS_AUDIO_META_FILE, &st) || st.st_mtime < g_tracks_start)
    {
        return NULL;
    }
    if (!g_file_get_contents(HLS_AUDIO_META_FILE, &contents, NULL, NULL))
    {
        return NULL;
    }
    return contents;
}

/* lang / title of audio rendition idx in the meta file: the block with
 * index=idx, or the idx-th block when the blocks have no index */
static void HlsAudioMetaGet(const gchar *contents, int idx, gchar **lang, gchar **title)
{
    gchar **lines = NULL;
    gchar *bLang = NULL;
    gchar *bTitle = NULL;
    int bIndex = -1;
    int pos = 0;
    int i;
    *lang = NULL;
    *title = NULL;
    if (!contents || idx < 0)
    {
        return;
    }
    lines = g_strsplit(contents, "\n", -1);
    for (i = 0; lines[i]; ++i)
    {
        gchar *line = g_strstrip(lines[i]);
        gboolean last = (NULL == lines[i + 1]) ? TRUE : FALSE;
        if (g_str_has_prefix(line, "index="))
        {
            bIndex = (int)strtol(line + 6, NULL, 10);
        }
        else if (g_str_has_prefix(line, "lang="))
        {
            g_free(bLang);
            bLang = g_strdup(line + 5);
        }
        else if (g_str_has_prefix(line, "title="))
        {
            g_free(bTitle);
            bTitle = g_strdup(line + 6);
        }
        if (!strcmp(line, "---") || (last && (bLang || bTitle)))
        {
            if (((bIndex >= 0) ? bIndex : pos) == idx)
            {
                *lang = (bLang && *bLang) ? g_strdup(bLang) : NULL;
                *title = (bTitle && *bTitle) ? g_strdup(bTitle) : NULL;
                break;
            }
            g_free(bLang);
            g_free(bTitle);
            bLang = bTitle = NULL;
            bIndex = -1;
            ++pos;
        }
    }
    g_free(bLang);
    g_free(bTitle);
    g_strfreev(lines);
}

/* ---------------------------------------------------------------- playbin3
 * playbin3 (--playbin3) has no n-audio / current-audio / get-audio-pad: it
 * announces every stream at once in a GstStreamCollection (codec, language,
 * caps) and plays the streams of a select-streams event. A track id is the
 * index of the stream among the streams of its type in the collection.
 */
static int SetStr(char **set, const char *val);
static GstStreamCollection *g_pb3_collection = NULL;
static GPtrArray *g_pb3_selected = NULL;   /* stream ids (gchar *) playbin3 plays */
/* a text stream switched to (its id): the flush seek once it is selected */
static gchar *g_pb3_text_flush = NULL;
static void FlushAfterSwitch(void);
/* stream id -> language: the manifest language (DASH lang, HLS EXT-X-MEDIA)
 * is in the first tags of a stream only, decodebin3 replaces them with the
 * parser tags once the stream plays */
static GHashTable *g_pb3_lang = NULL;

/* a stream of the collection got caps or tags later (hlsdemux2 knows the
 * codec of a rendition only once its data came): read the tracks again.
 * Any thread. */
static void Pb3StreamNotify(G_GNUC_UNUSED GstStreamCollection *collection, G_GNUC_UNUSED GstStream *stream,
                            G_GNUC_UNUSED GParamSpec *pspec, G_GNUC_UNUSED gpointer data)
{
    TracksMarkDirty();
}

static void Pb3DropCollection(void)
{
    if (g_pb3_collection)
    {
        g_signal_handlers_disconnect_by_func(g_pb3_collection, Pb3StreamNotify, NULL);
        gst_clear_object(&g_pb3_collection);
    }
}

void Pb3Reset(void)
{
    g_clear_pointer(&g_pb3_lang, g_hash_table_destroy);
    Pb3DropCollection();
    /* the only reference: unref frees it with its ids */
    g_clear_pointer(&g_pb3_selected, g_ptr_array_unref);
    g_clear_pointer(&g_pb3_text_flush, g_free);
}

/* the n-th stream of a type in the collection, NULL if there is none */
static GstStream *Pb3Stream(GstStreamType type, int n)
{
    guint i;
    int k = 0;
    for (i = 0; g_pb3_collection && i < gst_stream_collection_get_size(g_pb3_collection); ++i)
    {
        GstStream *s = gst_stream_collection_get_stream(g_pb3_collection, i);
        if (gst_stream_get_stream_type(s) & type)
        {
            if (k == n)
            {
                return s;
            }
            ++k;
        }
    }
    return NULL;
}

static int Pb3Count(GstStreamType type)
{
    int n = 0;
    while (Pb3Stream(type, n))
    {
        ++n;
    }
    return n;
}

/* index among its type of the selected stream of a type, -1 none */
static int Pb3Current(GstStreamType type)
{
    int n;
    GstStream *s = NULL;
    if (!g_pb3_selected)
    {
        /* no streams-selected yet (the preroll waits for a late keyframe):
         * playbin3 plays the first stream of each type by default */
        return Pb3Stream(type, 0) ? 0 : -1;
    }
    for (n = 0; NULL != (s = Pb3Stream(type, n)); ++n)
    {
        guint j;
        const gchar *id = gst_stream_get_stream_id(s);
        for (j = 0; id && g_pb3_selected && j < g_pb3_selected->len; ++j)
        {
            if (!g_strcmp0(id, g_ptr_array_index(g_pb3_selected, j)))
            {
                return n;
            }
        }
    }
    return -1;
}

/* play stream n of a type (-1: none of the type) instead of the selected
 * one, the other selected streams stay */
static int Pb3Select(GstStreamType type, int n)
{
    GList *ids = NULL;
    GstStream *want = (n >= 0) ? Pb3Stream(type, n) : NULL;
    guint j;
    if (!g_pb3_collection || (n >= 0 && !want))
    {
        return -1;
    }
    for (j = 0; g_pb3_selected && j < g_pb3_selected->len; ++j)
    {
        const gchar *id = g_ptr_array_index(g_pb3_selected, j);
        GstStream *s = NULL;
        guint i;
        /* keep the selected streams of the other types */
        for (i = 0; i < gst_stream_collection_get_size(g_pb3_collection); ++i)
        {
            GstStream *c = gst_stream_collection_get_stream(g_pb3_collection, i);
            if (!g_strcmp0(gst_stream_get_stream_id(c), id))
            {
                s = c;
                break;
            }
        }
        if (s && !(gst_stream_get_stream_type(s) & type))
        {
            ids = g_list_append(ids, g_strdup(id));
        }
    }
    if (!g_pb3_selected && type != GST_STREAM_TYPE_VIDEO && Pb3Stream(GST_STREAM_TYPE_VIDEO, 0))
    {
        /* nothing selected yet (-i before the first streams-selected): keep
         * the video, the default selection would have it */
        ids = g_list_append(ids, g_strdup(gst_stream_get_stream_id(Pb3Stream(GST_STREAM_TYPE_VIDEO, 0))));
    }
    if (want)
    {
        ids = g_list_append(ids, g_strdup(gst_stream_get_stream_id(want)));
    }
    if (!ids)
    {
        return -1;
    }
    gst_element_send_event(g_gst_playbin, gst_event_new_select_streams(ids));
    g_list_free_full(ids, g_free); /* the event copied the ids */
    return 0;
}

/* the language of a stream: from its tags, else the one remembered */
static gchar *Pb3Lang(GstStream *s, GstTagList *tags)
{
    gchar *lang = NULL;
    const gchar *id = gst_stream_get_stream_id(s);
    if (tags && gst_tag_list_get_string(tags, GST_TAG_LANGUAGE_CODE, &lang) && lang && id)
    {
        if (!g_pb3_lang)
        {
            g_pb3_lang = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_free);
        }
        g_hash_table_replace(g_pb3_lang, g_strdup(id), g_strdup(lang));
    }
    else if (!lang && id && g_pb3_lang && g_hash_table_lookup(g_pb3_lang, id))
    {
        lang = g_strdup(g_hash_table_lookup(g_pb3_lang, id));
    }
    return lang;
}

void Pb3TakeCollection(GstMessage *msg)
{
    GstStreamCollection *collection = NULL;
    gst_message_parse_stream_collection(msg, &collection);
    if (collection)
    {
        guint i;
        for (i = 0; i < gst_stream_collection_get_size(collection); ++i)
        {
            GstStream *s = gst_stream_collection_get_stream(collection, i);
            GstTagList *tags = gst_stream_get_tags(s);
            g_free(Pb3Lang(s, tags));
            if (tags)
            {
                gst_tag_list_unref(tags);
            }
        }
        Pb3DropCollection();
        g_pb3_collection = collection;
        g_signal_connect(collection, "stream-notify", G_CALLBACK(Pb3StreamNotify), NULL);
        TracksMarkDirty();
    }
}

void Pb3TakeSelected(GstMessage *msg)
{
    guint i;
    guint n = gst_message_streams_selected_get_size(msg);
    if (g_pb3_selected)
    {
        g_ptr_array_free(g_pb3_selected, TRUE);
    }
    g_pb3_selected = g_ptr_array_new_with_free_func(g_free);
    for (i = 0; i < n; ++i)
    {
        GstStream *s = gst_message_streams_selected_get_stream(msg, i);
        if (s)
        {
            g_ptr_array_add(g_pb3_selected, g_strdup(gst_stream_get_stream_id(s)));
            gst_object_unref(s);
        }
    }
    for (i = 0; g_pb3_text_flush && i < g_pb3_selected->len; ++i)
    {
        if (!g_strcmp0(g_ptr_array_index(g_pb3_selected, i), g_pb3_text_flush))
        {
            g_clear_pointer(&g_pb3_text_flush, g_free);
            FlushAfterSwitch();
        }
    }
    TracksMarkDirty();
}

/*
 * playbin3: the channels the demuxer gave a stream of caps name `name`,
 * 0 none - up from the audio sink's pad through ghost pads, queues and
 * parsers (internal links), at most to an element with more inputs. playbin
 * stops at the demuxer's caps in front of the dvb sink, playbin3 parses
 * them: aacparse counts the program config element of HE-AAC v2 with
 * implicit PS (one mono element, 1 channel) where qtdemux has the 2 of the
 * sample entry.
 */
static gint Pb3SourceChannels(GstPad *sinkpad, const gchar *name)
{
    GstPad *pad = gst_pad_get_peer(sinkpad);
    gint channels = 0;
    int steps;
    for (steps = 0; pad && steps < 32; ++steps)
    {
        GstCaps *caps = gst_pad_get_current_caps(pad);
        GstPad *next = NULL;
        GstPad *in = NULL;
        GstIterator *it = NULL;
        GValue v = G_VALUE_INIT;
        gint ch = 0;
        if (caps)
        {
            if (gst_caps_get_size(caps) > 0 && gst_structure_has_name(gst_caps_get_structure(caps, 0), name) &&
                gst_structure_get_int(gst_caps_get_structure(caps, 0), "channels", &ch) && ch > 0)
            {
                channels = ch; /* the one furthest up counts */
            }
            gst_caps_unref(caps);
        }
        it = gst_pad_iterate_internal_links(pad);
        if (it)
        {
            if (GST_ITERATOR_OK == gst_iterator_next(it, &v))
            {
                in = GST_PAD(g_value_dup_object(&v));
                g_value_unset(&v);
                if (GST_ITERATOR_OK == gst_iterator_next(it, &v))
                {
                    /* several inputs: which one is ours is not known */
                    g_value_unset(&v);
                    gst_object_unref(in);
                    in = NULL;
                }
            }
            gst_iterator_free(it);
        }
        if (in)
        {
            next = gst_pad_get_peer(in);
            gst_object_unref(in);
        }
        gst_object_unref(pad);
        pad = next;
    }
    if (pad)
    {
        gst_object_unref(pad);
    }
    return channels;
}

/*
 * playbin3: the caps of what the sink of a type gets now, NULL none. The
 * collection has the parsed caps (aacparse: HE-AAC v2 with implicit PS 1
 * channel, Pb3SourceChannels) or none at all (hlsdemux2 before the data
 * came). Audio: the audio sink's pad with the demuxer's channels, as
 * playbin's lists have them (the frame probe goes there too, idx the
 * stream); text: the demuxer's caps above the subtitle parser, *demux its
 * factory. Main thread.
 */
static GstCaps *Pb3PlayedCaps(GstStreamType type, int idx, gchar **demux)
{
    GstElement *sink = NULL;
    GstPad *pad = NULL;
    GstCaps *caps = NULL;
    *demux = NULL;
    g_object_get(G_OBJECT(g_gst_playbin), (type == GST_STREAM_TYPE_AUDIO) ? "audio-sink" : "text-sink", &sink, NULL);
    if (sink)
    {
        pad = gst_element_get_static_pad(sink, "sink");
        gst_object_unref(sink);
    }
    if (!pad)
    {
        return NULL;
    }
    TracksWatchCaps(pad);
    if (type == GST_STREAM_TYPE_AUDIO)
    {
        gint ch = 0;
        gint src = 0;
        caps = gst_pad_get_current_caps(pad);
        if (caps && gst_caps_get_size(caps) > 0)
        {
            const GstStructure *s = gst_caps_get_structure(caps, 0);
            gst_structure_get_int(s, "channels", &ch);
            src = Pb3SourceChannels(pad, gst_structure_get_name(s));
            if (src > 0 && src != ch)
            {
                caps = gst_caps_make_writable(caps);
                gst_caps_set_simple(caps, "channels", G_TYPE_INT, src, NULL);
            }
        }
        AudioInfoWatch(pad, idx, caps);
    }
    else
    {
        caps = SubtitleSourceCaps(pad, demux);
    }
    gst_object_unref(pad);
    if (caps && 0 == gst_caps_get_size(caps))
    {
        gst_caps_unref(caps);
        caps = NULL;
    }
    return caps;
}

/* the tracks of a type from the collection; caps and tags may be NULL.
 * One more slot for the closed captions (CC1). *unknown: the tracks
 * without caps and codec tag yet, and the audio stream that plays while
 * its sink has no caps */
static int Pb3Fill(GstStreamType type, TrackDescription_t **tracks, int *unknown)
{
    int n = Pb3Count(type);
    int current = (type == GST_STREAM_TYPE_VIDEO) ? -1 : Pb3Current(type);
    int i;
    *tracks = g_new0(TrackDescription_t, n + 1);
    *unknown = 0;
    for (i = 0; i < n; ++i)
    {
        GstStream *s = Pb3Stream(type, i);
        GstCaps *caps = gst_stream_get_caps(s);
        GstTagList *tags = gst_stream_get_tags(s);
        const GstStructure *str = (caps && gst_caps_get_size(caps) > 0) ? gst_caps_get_structure(caps, 0) : NULL;
        TrackDescription_t *t = &(*tracks)[i];
        gchar *lang = NULL;
        gchar *codec = NULL;
        gchar *demux = NULL;
        const gchar *codecTag = (type == GST_STREAM_TYPE_AUDIO) ? GST_TAG_AUDIO_CODEC :
                                (type == GST_STREAM_TYPE_TEXT) ? GST_TAG_SUBTITLE_CODEC : GST_TAG_VIDEO_CODEC;
        t->Id = i;
        t->progressive = -1;
        if (i == current)
        {
            GstCaps *played = Pb3PlayedCaps(type, i, &demux);
            const GstStructure *p = played ? gst_caps_get_structure(played, 0) : NULL;
            if (!p && type == GST_STREAM_TYPE_AUDIO)
            {
                /* the sink has no caps yet: the list waits (up to 2 s) for
                 * them, the first a_l a front end shows has the channels */
                ++*unknown;
            }
            /* audio: the parsed caps of the same codec (not decoded audio,
             * it says nothing of the stream); text: when the collection
             * has none */
            if (p && ((type == GST_STREAM_TYPE_AUDIO) ?
                      (str ? gst_structure_has_name(p, gst_structure_get_name(str)) : !gst_structure_has_name(p, "audio/x-raw")) :
                      !str))
            {
                if (caps)
                {
                    gst_caps_unref(caps);
                }
                caps = played;
                played = NULL;
                str = p;
            }
            if (played)
            {
                gst_caps_unref(played);
            }
            if (GST_STREAM_TYPE_TEXT == type && !demux && (!str || gst_structure_has_name(str, "text/x-raw")))
            {
                /* the played text without its demuxer's caps yet: plain
                 * text would name it SUBRIP, 2 ms before WEBVTT (live HLS)
                 * - the list waits (up to 2 s) */
                ++*unknown;
            }
        }
        lang = Pb3Lang(s, tags);
        if (tags)
        {
            gst_tag_list_get_string(tags, codecTag, &codec);
        }
        if (!codec && str && type != GST_STREAM_TYPE_VIDEO)
        {
            /* no codec tag before the stream plays: the name from the caps
             * ("MPEG-4 AAC" for audio/mpeg mpegversion 4, like the parser tag) */
            codec = gst_pb_utils_get_codec_description(caps);
        }
        if (codec && type == GST_STREAM_TYPE_AUDIO && Eac3TaggedAc3(str, codec))
        {
            g_free(codec);
            codec = gst_pb_utils_get_codec_description(caps);
        }
        SetStr(&(t->Name), lang ? lang : "und");
        SetStr(&(t->Encoding), (type == GST_STREAM_TYPE_VIDEO || !codec) ? (str ? gst_structure_get_name(str) : "unknown") : codec);
        if (type == GST_STREAM_TYPE_TEXT && (str || codec))
        {
            /* the collection has the demuxer's caps */
            const gchar *enc = SubtitleEncoding(str, demux, codec);
            if (enc)
            {
                SetStr(&(t->Encoding), enc);
            }
        }
        if (!str && !codec)
        {
            ++*unknown;
        }
        if (type == GST_STREAM_TYPE_AUDIO)
        {
            t->Extra = AudioExtra(str, tags, i, NULL);
        }
        else if (type == GST_STREAM_TYPE_TEXT)
        {
            t->Extra = SubtitleExtra(tags, i);
        }
        else if (str)
        {
            gst_structure_get_int(str, "width", &t->width);
            gst_structure_get_int(str, "height", &t->height);
            t->frame_rate = TracksFrameRate(str);
            t->Extra = VideoExtra(str, tags);
        }
        g_free(lang);
        g_free(codec);
        g_free(demux);
        if (tags)
        {
            gst_tag_list_unref(tags);
        }
        if (caps)
        {
            gst_caps_unref(caps);
        }
    }
    if (GST_STREAM_TYPE_AUDIO == type && *unknown > 0)
    {
        /* an HLS rendition never played and without CODECS in the playlist
         * gives no caps; the renditions of a group are alternatives of one
         * codec: when all known tracks have the same, the others have it */
        const gchar *known = NULL;
        gboolean same = TRUE;
        for (i = 0; i < n; ++i)
        {
            const gchar *e = (*tracks)[i].Encoding;
            if (e && strcmp(e, "unknown"))
            {
                if (known && strcmp(known, e))
                {
                    same = FALSE;
                }
                known = e;
            }
        }
        if (known && same)
        {
            gchar *enc = g_strdup(known);
            for (i = 0; i < n; ++i)
            {
                if ((*tracks)[i].Encoding && !strcmp((*tracks)[i].Encoding, "unknown"))
                {
                    SetStr(&((*tracks)[i].Encoding), enc);
                }
            }
            g_free(enc);
        }
    }
    return n;
}

static int GetCurrentTrack(const char *type, int *idx)
{
    if (isPlaybin3())
    {
        *idx = Pb3Current(!strcmp(type, "current-audio") ? GST_STREAM_TYPE_AUDIO :
                          !strcmp(type, "current-text") ? GST_STREAM_TYPE_TEXT : GST_STREAM_TYPE_VIDEO);
        return *idx;
    }
    if (!isPlaybin())
    {
        /* DASH pipeline: one video track, the linked audio adaptation set */
        g_mutex_lock(&g_dash_lock);
        if (!strcmp(type, "current-audio"))
        {
            *idx = g_dash.audioLinked;
        }
        else if (!strcmp(type, "current-video"))
        {
            *idx = g_dash.videoLinked ? 0 : -1;
        }
        else
        {
            *idx = -1;
        }
        g_mutex_unlock(&g_dash_lock);
        return *idx;
    }
    g_object_get(G_OBJECT (g_gst_playbin), type, idx, NULL);
    return *idx;
}

static gboolean SettledInPlaying(void)
{
    GstState state = GST_STATE_NULL, pending = GST_STATE_VOID_PENDING;
    if (!g_gst_playbin)
    {
        return FALSE;
    }
    gst_element_get_state(g_gst_playbin, &state, &pending, 0);
    return (GST_STATE_PLAYING == state && GST_STATE_VOID_PENDING == pending) ? TRUE : FALSE;
}

static gboolean StreamSeekable(void)
{
    gboolean seekable = FALSE;
    GstQuery *query = gst_query_new_seeking(GST_FORMAT_TIME);
    if (gst_element_query(g_gst_playbin, query))
    {
        gst_query_parse_seeking(query, NULL, &seekable, NULL, NULL);
    }
    gst_query_unref(query);
    return seekable;
}

/* the switch drops what the old stream queued: a flush seek 1 s back,
 * only where the source can seek (a live source would restart wrong) */
static void FlushAfterSwitch(void)
{
    int64_t ppos = 0;
    if (StreamSeekable() && 0 == backend_query_position(&ppos))
    {
        ppos -= 1000;
        if (ppos < 0)
        {
            ppos = 0;
        }
        backend_seek_absolute(ppos / 1000.0);
    }
}

/* runs on a GStreamer pool thread: see SelectSubtitleStream */
static void ForceSelectorCommit(GstElement *selector, gpointer user_data)
{
    (void)selector;
    gst_pad_send_event(GST_PAD(user_data), gst_event_new_custom(GST_EVENT_CUSTOM_DOWNSTREAM_OOB,
                       gst_structure_new_empty("gstplayer2-force-selector-commit")));
}

static int SelectSubtitleStream(int i)
{
    int n_text = 0;
    GstPad *textPad = NULL;
    g_object_get (G_OBJECT (g_gst_playbin), "n-text", &n_text, NULL);
    if (i >= n_text)
    {
        return -1;
    }
    /* reading "current-text" right back still gives the old stream (1.28:
     * the selector switches lazily, see below) - the s_c line follows once
     * the new one is active */
    g_object_set (G_OBJECT (g_gst_playbin), "current-text", i, NULL);
    g_subtitle_idx = i;
    TracksMarkDirty();
    /* GStreamer >= 1.28: input-selector only records a pending active pad,
     * committed by the next buffer or event on one of its pads - seconds
     * away for a sparse stream (PGS). A flush seek in that window deadlocks
     * (found by servicemp3). An event of our own commits it now, sent from
     * a pool thread as the commit waits for the selector's writer lock. */
    if (i >= 0 && g_signal_lookup("get-text-pad", G_OBJECT_TYPE(g_gst_playbin)))
    {
        g_signal_emit_by_name(g_gst_playbin, "get-text-pad", i, &textPad);
    }
    if (textPad)
    {
        GstElement *selector = gst_pad_get_parent_element(textPad);
        if (selector)
        {
            gst_element_call_async(selector, ForceSelectorCommit, textPad, (GDestroyNotify)gst_object_unref);
            gst_object_unref(selector);
        }
        else
        {
            gst_object_unref(textPad);
        }
    }
    return 0;
}

/* the text stream of playbin / playbin3 off (none for the DASH pipeline) */
static void TextStreamOff(void)
{
    if (isPlaybin3())
    {
        /* select-streams without a text stream, only when one plays */
        if (Pb3Current(GST_STREAM_TYPE_TEXT) >= 0)
        {
            Pb3Select(GST_STREAM_TYPE_TEXT, -1);
        }
    }
    else if (isPlaybin())
    {
        g_object_set(G_OBJECT(g_gst_playbin), "current-text", -1, NULL);
    }
}

static int SelectSubtitleTrack(unsigned int i)
{
    int ret = -1;
    if (CC_TRACK_ID == i)
    {
        /* the closed captions of the video: the pipeline's text stream off */
        if (isDashPipeline() || !CcAvailable())
        {
            return -1;
        }
        /* the text stream off as "s-1" does: playbin commits it only in
         * PLAYING; a switch still waiting is replaced */
        if (isPlaybin() && !SettledInPlaying())
        {
            g_text_switch_deferred = -1;
        }
        else
        {
            g_text_switch_deferred = -2;
            TextStreamOff();
        }
        CcEnable(TRUE);
        g_subtitle_idx = CC_TRACK_ID;
        TracksMarkDirty();
        return 0;
    }
    if (g_cc_enabled)
    {
        CcEnable(FALSE);
    }
    if (isPlaybin3())
    {
        GstStream *s = Pb3Stream(GST_STREAM_TYPE_TEXT, (int)i);
        const gchar *id = s ? gst_stream_get_stream_id(s) : NULL;
        g_autofree gchar *uri = NULL;
        gboolean already = FALSE, file;
        guint k;
        for (k = 0; id && g_pb3_selected && k < g_pb3_selected->len; ++k)
        {
            already = already || !g_strcmp0(g_ptr_array_index(g_pb3_selected, k), id);
        }
        g_object_get(g_gst_playbin, "current-uri", &uri, NULL);
        /* a file demuxer gives a text stream ahead of the time (MP4: the
         * cues of 13 and 22 s at 10 s, while the stream was not selected -
         * lost; CEA-608 MOV: all in the first second, before "s"): the
         * flush seek as with playbin, once playbin3 selected it. HLS / DASH
         * fetch a text stream only when it is selected */
        file = id && uri && !strstr(uri, ".m3u8") && !strstr(uri, ".mpd");
        g_clear_pointer(&g_pb3_text_flush, g_free);
        if (already)
        {
            /* it plays already: no select-streams (sent with the flush seek
             * right after it, playbin3 stood at 240 ms) */
            g_subtitle_idx = (int)i;
            TracksMarkDirty();
            if (file)
            {
                FlushAfterSwitch();
            }
            return 0;
        }
        ret = Pb3Select(GST_STREAM_TYPE_TEXT, (int)i);
        if (0 == ret)
        {
            g_subtitle_idx = (int)i;
            if (file)
            {
                g_pb3_text_flush = g_strdup(id);
            }
        }
        return ret;
    }
    if (!isPlaybin())
    {
        /* DASH pipeline: subtitle adaptation sets are not played */
        return -1;
    }
    if (g_subtitle_num > 0)
    {
        /* the commit cannot finish while a streaming thread is blocked in
         * the text sink (pause, buffering, preroll after a seek): the
         * switch waits for PLAYING */
        if (!SettledInPlaying())
        {
            /* the range check of SelectSubtitleStream now: the answer
             * must not be sts 0 for a stream that is not there */
            int n_text = 0;
            g_object_get(G_OBJECT(g_gst_playbin), "n-text", &n_text, NULL);
            if ((int)i < 0 || (int)i >= n_text)
            {
                return -1;
            }
            g_text_switch_deferred = (int)i;
            g_subtitle_idx = (int)i;
            return 0;
        }
        g_text_switch_deferred = -2;
        ret = SelectSubtitleStream(i);
        if (0 == ret)
        {
            FlushAfterSwitch();
        }
    }
    else
    {
        g_subtitle_idx = i;
        ret = 0;
    }
    return ret;
}


int SelectAudioStream(int i)
{
    int n_audio = 0;
    g_object_get (G_OBJECT (g_gst_playbin), "n-audio", &n_audio, NULL);
    if (i < 0 || i >= n_audio)
    {
        return -1;
    }
    /* playbin takes the switch over in its streaming thread: reading
     * "current-audio" right back still gives the old stream. The a_c line
     * follows once the new one plays. */
    g_object_set (G_OBJECT (g_gst_playbin), "current-audio", i, NULL);
    g_audio_idx = i;
    TracksMarkDirty();
    return 0;
}

static int SelectAudioTrack(unsigned int i)
{
    int ret = -1;
    if (isPlaybin3())
    {
        if (0 == Pb3Count(GST_STREAM_TYPE_AUDIO))
        {
            /* before the collection: taken once it is there (-i) */
            g_audio_idx = (int)i;
            return 0;
        }
        ret = Pb3Select(GST_STREAM_TYPE_AUDIO, (int)i);
        if (0 == ret)
        {
            g_audio_idx = (int)i;
        }
        return ret;
    }
    if (!isPlaybin())
    {
        /* DASH pipeline: before the demuxer exposed its pads the set is
         * taken at the start (-i), later the audio branch is rebuilt */
        if (g_audio_num == 0)
        {
            g_audio_idx = i;
            return 0;
        }
        ret = dashSwitchAudio((int)i);
        g_audio_idx = g_dash.audioLinked;
        return ret;
    }
    if (g_audio_num > 0)
    {
        /* switch first, then flush: the seek drops the audio the old
         * stream queued (it played on before); the same pending selector
         * commit as with subtitles - not while the sink holds a thread */
        if (!SettledInPlaying())
        {
            /* the range check of SelectAudioStream now (a7 with 2 tracks
             * while paused answered sts 0) */
            int n_audio = 0;
            g_object_get(G_OBJECT(g_gst_playbin), "n-audio", &n_audio, NULL);
            if ((int)i < 0 || (int)i >= n_audio)
            {
                return -1;
            }
            g_audio_switch_deferred = (int)i;
            g_audio_idx = (int)i;
            return 0;
        }
        g_audio_switch_deferred = -2;
        ret = SelectAudioStream(i);
        if (0 == ret)
        {
            FlushAfterSwitch();
        }
    }
    else
    {
        g_audio_idx = i;
        ret = 0;
    }
    return ret;
}

void TracksDeferAudio(int i)
{
    g_audio_switch_deferred = i;
    g_audio_idx = i;
}

/* the pipeline reached PLAYING: switches that had to wait */
void TracksApplyDeferred(void)
{
    int i;
    if (!isPlaybin())
    {
        return;
    }
    if (g_audio_switch_deferred >= 0)
    {
        i = g_audio_switch_deferred;
        g_audio_switch_deferred = -2;
        if (0 == SelectAudioStream(i))
        {
            FlushAfterSwitch();
        }
    }
    if (g_text_switch_deferred >= -1)
    {
        i = g_text_switch_deferred;
        g_text_switch_deferred = -2;
        if (0 == SelectSubtitleStream(i) && i >= 0)
        {
            FlushAfterSwitch();
        }
        if (i < 0 && g_cc_enabled)
        {
            /* the text stream went off for the closed captions */
            g_subtitle_idx = CC_TRACK_ID;
        }
    }
}

static int SetStr(char **set, const char *val)
{
    int ret = -1;
    if (NULL != set && NULL != val)
    {
        g_free(*set);
        *set = g_strdup(val);
        ret = 0;
    }
    return ret;
}

static void FillAudioTracks(void)
{
    gint i = 0;
    gint n_audio = 0;

    TracksFree(&g_audio_tracks, &g_audio_num);

    if (isPlaybin3())
    {
        /* the collection names every stream at once; one without caps
         * and codec tag yet ("unknown") counts as missing: the list waits
         * up to 2 s for it, as playbin's does */
        int unknown = 0;
        g_audio_num = Pb3Fill(GST_STREAM_TYPE_AUDIO, &g_audio_tracks, &unknown);
        g_audio_total = g_audio_num + unknown;
        return;
    }

    if (!isPlaybin())
    {
        /* DASH pipeline: one track per audio adaptation set */
        g_mutex_lock(&g_dash_lock);
        n_audio = g_dash.audioPads ? (gint)g_dash.audioPads->len : 0;
        g_audio_tracks = g_new0(TrackDescription_t, n_audio);
        for (i = 0; i < n_audio; i++)
        {
            GstPad *pad = g_ptr_array_index(g_dash.audioPads, i);
            GstEvent *tagEvent = NULL;
            gchar *lang = g_strdup(g_object_get_data(G_OBJECT(pad), "e2i-lang"));
            guint idx = 0;
            TrackDescription_t *track = &g_audio_tracks[i];
            /* a pad can hold several tag events (global and stream scope,
             * later ones from downstream elements) */
            while (!lang && NULL != (tagEvent = gst_pad_get_sticky_event(pad, GST_EVENT_TAG, idx++)))
            {
                GstTagList *tags = NULL;
                gst_event_parse_tag(tagEvent, &tags);
                if (tags)
                {
                    gst_tag_list_get_string(tags, GST_TAG_LANGUAGE_CODE, &lang);
                }
                gst_event_unref(tagEvent);
            }
            track->Id = i;
            SetStr(&(track->Name), lang ? lang : "und");
            SetStr(&(track->Encoding), (i == g_dash.audioLinked && g_dash.audioEncoding) ? g_dash.audioEncoding : "audio/mp4");
            if (i == g_dash.audioLinked && g_dash.audioCaps)
            {
                /* the played set: codec name and c/d/sr, as the playbin list */
                g_autoptr(GstCaps) caps = gst_caps_new_full(gst_structure_copy(g_dash.audioCaps), NULL);
                g_autofree gchar *desc = gst_pb_utils_get_codec_description(caps);
                if (desc)
                {
                    SetStr(&(track->Encoding), desc);
                }
                track->Extra = AudioExtra(g_dash.audioCaps, NULL, i, NULL);
            }
            g_free(lang);
        }
        g_mutex_unlock(&g_dash_lock);
        g_audio_num = n_audio;
        /* until no-more-pads more adaptation sets may come */
        g_audio_total = g_dash.noMorePads ? n_audio : n_audio + 1;
        return;
    }

    g_object_get(g_gst_playbin, "n-audio", &n_audio, NULL);

    g_audio_tracks = g_new0(TrackDescription_t, n_audio);

    /* HLS: the renditions' language and name, as servicemp3 */
    g_autofree gchar *hlsMeta = (n_audio > 0) ? HlsAudioMetaLoad() : NULL;
    int j = 0;
    for (i = 0; i < n_audio; i++)
    {
        gchar *g_codec   = NULL;
        gchar *g_lang    = NULL;
        GstTagList *tags = NULL;
        GstPad* pad = 0;
        g_signal_emit_by_name (g_gst_playbin, "get-audio-pad", i, &pad);
        if (!pad)
        {
            continue;
        }
        GstCaps* caps = gst_pad_get_current_caps(pad);
        TracksWatchCaps(pad);
        AudioInfoWatch(pad, i, caps);
        gst_object_unref(pad);

        TrackDescription_t *track = &g_audio_tracks[j];
        track->Id = i;
        SetStr(&(track->Name), "und");
        if (caps)
        {
            SetStr(&(track->Encoding), gst_structure_get_name(gst_caps_get_structure(caps, 0)));
        }

        g_codec = NULL;
        g_lang = NULL;
        g_signal_emit_by_name (g_gst_playbin, "get-audio-tags", i, &tags);
        if (tags && GST_IS_TAG_LIST(tags))
        {
            if (gst_tag_list_get_string(tags, GST_TAG_AUDIO_CODEC, &g_codec))
            {
                if (!Eac3TaggedAc3(caps ? gst_caps_get_structure(caps, 0) : NULL, g_codec))
                {
                    SetStr(&(track->Encoding), (char *)g_codec);
                }
                else
                {
                    /* the name of the caps ("E-AC-3 (ATSC A/52B)", as playbin3),
                     * not the caps name */
                    g_autofree gchar *desc = gst_pb_utils_get_codec_description(caps);
                    if (desc)
                    {
                        SetStr(&(track->Encoding), desc);
                    }
                }
                g_free(g_codec);
            }
            if (gst_tag_list_get_string(tags, GST_TAG_LANGUAGE_CODE, &g_lang))
            {
                SetStr(&(track->Name), (char *)g_lang);
                g_free(g_lang);
            }
        }
        g_autofree gchar *hlsLang = NULL;
        g_autofree gchar *hlsTitle = NULL;
        HlsAudioMetaGet(hlsMeta, i, &hlsLang, &hlsTitle);
        if (hlsLang)
        {
            SetStr(&(track->Name), hlsLang);
        }
        track->Extra = AudioExtra(caps ? gst_caps_get_structure(caps, 0) : NULL,
                                  (tags && GST_IS_TAG_LIST(tags)) ? tags : NULL, i, hlsTitle);
        if (tags && GST_IS_TAG_LIST(tags))
        {
            gst_tag_list_unref(tags);
        }
        if (caps)
        {
            gst_caps_unref(caps);
        }
        if (!track->Encoding)
        {
            /* neither caps nor a codec tag yet (a TS stream before its parser
             * saw data): leave it out for now, the caps watch brings it */
            g_free(track->Extra);
            track->Extra = NULL;
            g_free(track->Name);
            track->Name = NULL;
            continue;
        }
        ++j;
    }
    g_audio_num = j;
    g_audio_total = n_audio;
}

/* a track list is complete, or we waited long enough for the rest */
static gboolean TrackListReady(const int num, const int total, gint64 *since)
{
    gint64 now = g_get_monotonic_time() / 1000;
    if (num >= total)
    {
        *since = 0;
        return TRUE;
    }
    if (0 == *since)
    {
        *since = now;
    }
    return (now - *since >= 2000) ? TRUE : FALSE;
}

static void FillVideoTracks(void)
{
    GstPad *videopad = NULL;
    int n_video = 0;
    int i = 0;
    int j = 0;

    /* read again every time: the caps may not have been there before */
    TracksFree(&g_video_tracks, &g_video_num);

    if (isPlaybin3())
    {
        int unknown = 0;
        g_video_num = Pb3Fill(GST_STREAM_TYPE_VIDEO, &g_video_tracks, &unknown);
    }
    else if (!isPlaybin())
    {
        /* DASH pipeline: the one linked video stream */
        g_mutex_lock(&g_dash_lock);
        if (g_dash.vsink && g_dash.videoEncoding)
        {
            g_video_tracks = g_new0(TrackDescription_t, 1);
            g_video_tracks[0].Id = 0;
            SetStr(&(g_video_tracks[0].Name), "und");
            SetStr(&(g_video_tracks[0].Encoding), g_dash.videoEncoding);
            g_video_tracks[0].width = g_dash.videoWidth;
            g_video_tracks[0].height = g_dash.videoHeight;
            g_video_tracks[0].frame_rate = g_dash.videoFrameRate;
            g_video_tracks[0].progressive = -1;
            /* HDR / Dolby Vision / profile as with playbin */
            g_video_tracks[0].Extra = g_dash.videoCaps ? VideoExtra(g_dash.videoCaps, NULL) : NULL;
            g_video_num = 1;
        }
        g_mutex_unlock(&g_dash_lock);
    }
    else
    {
        g_object_get(g_gst_playbin, "n-video", &n_video, NULL);
    }

    if (n_video > 0)
    {
        g_video_tracks = g_new0(TrackDescription_t, n_video);

        for (i = 0; i < n_video; i++)
        {
            videopad = NULL;
            g_signal_emit_by_name(g_gst_playbin, "get-video-pad", i, &videopad);
            if (videopad)
            {
                GstCaps* caps = gst_pad_get_current_caps(videopad);
                TracksWatchCaps(videopad);
                if (caps)
                {
                    GstStructure *str = gst_caps_get_structure (caps, 0);
                    /* a cover picture (ID3 APIC, MP4 covr) is a still image,
                     * not a video: the stream stays audio only (m_t) */
                    if(str && !g_str_has_prefix(gst_structure_get_name(str), "image/"))
                    {
                        const gchar *g_type = gst_structure_get_name(str);

                        TrackDescription_t *track = &g_video_tracks[j];
                        track->Id = i;
                        SetStr(&(track->Name), "und");
                        SetStr(&(track->Encoding), g_type);

                        gst_structure_get_int(str, "width",  &track->width);
                        gst_structure_get_int(str, "height", &track->height);
                        track->frame_rate = TracksFrameRate(str);
                        track->progressive = -1;
                        {
                            GstTagList *vtags = NULL;
                            g_signal_emit_by_name(g_gst_playbin, "get-video-tags", i, &vtags);
                            track->Extra = VideoExtra(str, (vtags && GST_IS_TAG_LIST(vtags)) ? vtags : NULL);
                            if (vtags)
                            {
                                gst_tag_list_unref(vtags);
                            }
                        }
                        ++j;
                    }
                    gst_caps_unref(caps);
                }
                gst_object_unref (videopad);
            }
        }
        g_video_num = j;
    }

    /* what the sink reported wins: it shows what is really decoded - the
     * frame rate only where the caps have none (UpdateVideoTrackInf_2) */
    if (g_video_num > 0)
    {
        TrackDescription_t *track = NULL;
        GetCurrentTrack("current-video", &g_video_idx);
        track = GetVideoTrackForUpdate();
        if (track)
        {
            if (g_video_sink_inf.width > 0 && g_video_sink_inf.height > 0)
            {
                track->width = g_video_sink_inf.width;
                track->height = g_video_sink_inf.height;
            }
            if (g_video_sink_inf.frame_rate > 0 && 0 == track->frame_rate)
            {
                track->frame_rate = g_video_sink_inf.frame_rate;
            }
            if (g_video_sink_inf.progressive >= 0)
            {
                track->progressive = g_video_sink_inf.progressive;
            }
        }
    }
}

/* the closed captions of the video (CC1), as exteplayer3 names them
 * (cc_ffmpeg.c) */
static void CcTrackFill(TrackDescription_t *track)
{
    track->Id = CC_TRACK_ID;
    SetStr(&(track->Encoding), "S_TEXT/EIA608");
    SetStr(&(track->Name), "und");
    track->Extra = g_strdup(",\"f\":0,\"t\":\"CC1\"");
}

static void FillSubtitlesTracks(void)
{
    gint i = 0;
    gint n_subtitles = 0;

    TracksFree(&g_subtitle_tracks, &g_subtitle_num);

    if (isPlaybin3())
    {
        int unknown = 0;
        g_subtitle_num = Pb3Fill(GST_STREAM_TYPE_TEXT, &g_subtitle_tracks, &unknown);
        g_subtitle_total = g_subtitle_num + unknown;
        if (CcAvailable())
        {
            /* Pb3Fill left the slot for it */
            CcTrackFill(&g_subtitle_tracks[g_subtitle_num]);
            ++g_subtitle_num;
            ++g_subtitle_total;
        }
        return;
    }

    if (!isPlaybin())
    {
        /* DASH pipeline: subtitle adaptation sets are not played */
        g_subtitle_num = 0;
        return;
    }

    g_object_get(g_gst_playbin, "n-text", &n_subtitles, NULL);

    /* one more for the closed captions of the video (CC1) */
    g_subtitle_tracks = g_new0(TrackDescription_t, n_subtitles + 1);

    int j = 0;
    /* tracks with caps but no tags yet: the demuxer's language and title
     * come a moment later (Matroska: 70 ms), the list waits for them */
    int untagged = 0;
    for (i = 0; i < n_subtitles; i++)
    {
        gchar *g_codec   = NULL;
        gchar *g_lang    = NULL;
        GstTagList *tags = NULL;
        GstPad* pad = 0;
        g_signal_emit_by_name (g_gst_playbin, "get-text-pad", i, &pad);
        if (!pad)
        {
            continue;
        }
        GstCaps* caps = gst_pad_get_current_caps(pad);
        gchar *demux = NULL;
        GstCaps *srcCaps = caps ? SubtitleSourceCaps(pad, &demux) : NULL;
        TracksWatchCaps(pad);
        gst_object_unref(pad);

        TrackDescription_t *track = &g_subtitle_tracks[j];
        track->Id = i;
        SetStr(&(track->Name), "und");
        if (caps)
        {
            SetStr(&(track->Encoding), gst_structure_get_name(gst_caps_get_structure(caps, 0)));
        }

        g_signal_emit_by_name (g_gst_playbin, "get-text-tags", i, &tags);
        if (!tags || !GST_IS_TAG_LIST(tags) || gst_tag_list_is_empty(tags))
        {
            ++untagged;
        }
        track->Extra = SubtitleExtra((tags && GST_IS_TAG_LIST(tags)) ? tags : NULL, i);
        if (tags && GST_IS_TAG_LIST(tags))
        {
            if (gst_tag_list_get_string(tags, GST_TAG_SUBTITLE_CODEC, &g_codec))
            {
                SetStr(&(track->Encoding), (char *)g_codec);
            }
            if (gst_tag_list_get_string(tags, GST_TAG_LANGUAGE_CODE, &g_lang))
            {
                SetStr(&(track->Name), (char *)g_lang);
                g_free(g_lang);
            }
            gst_tag_list_unref(tags);
        }
        if (caps)
        {
            /* exteplayer3's name: from the demuxer's caps (a parser made
             * text/x-raw of ASS / WebVTT), else the tag, else the caps */
            const GstStructure *src = (srcCaps && gst_caps_get_size(srcCaps) > 0) ? gst_caps_get_structure(srcCaps, 0) :
                                      gst_caps_get_structure(caps, 0);
            const gchar *enc = SubtitleEncoding(src, demux, g_codec);
            if (!enc && src != gst_caps_get_structure(caps, 0))
            {
                enc = SubtitleEncoding(gst_caps_get_structure(caps, 0), demux, g_codec);
            }
            if (enc)
            {
                SetStr(&(track->Encoding), enc);
            }
            gst_caps_unref(caps);
        }
        else if (g_codec && SubtitleEncoding(NULL, NULL, g_codec))
        {
            SetStr(&(track->Encoding), SubtitleEncoding(NULL, NULL, g_codec));
        }
        g_free(g_codec);
        g_free(demux);
        if (srcCaps)
        {
            gst_caps_unref(srcCaps);
        }
        if (!track->Encoding)
        {
            /* nothing known yet: comes with the caps (see the audio list) */
            g_free(track->Name);
            track->Name = NULL;
            g_free(track->Extra);
            track->Extra = NULL;
            continue;
        }
        ++j;
    }
    if (CcAvailable())
    {
        CcTrackFill(&g_subtitle_tracks[j]);
        ++j;
        ++n_subtitles;
    }
    g_subtitle_num = j;
    g_subtitle_total = n_subtitles + untagged;
}

/* the language as exteplayer3 gives it: ISO 639-2/B ("ger", "fre"); the
 * demuxers give ISO 639-1 ("de") or 639-2/T ("deu") as the stream has it
 * (OpenPLi's servicemp3 converts the same way) */
static const char *LanguageCode(const char *code)
{
    const gchar *b = NULL;
    if (code && strcmp(code, "und") && (2 == strlen(code) || 3 == strlen(code)))
    {
        b = gst_tag_get_language_code_iso_639_2B(code);
    }
    return b ? b : code;
}

/* picture subtitles: without -G taken and dropped, not offered (as
 * exteplayer3 without -G); with -G PGS, DVB and VobSub (no decoder for
 * XSUB). The same for s_l and the list positions of si<n> */
static gboolean TrackHidden(const char type, const TrackDescription_t *t)
{
    const gchar *e = t->Encoding;
    if ('s' != type || !e || (!g_str_has_prefix(e, "S_GRAPHIC/") && !g_str_has_prefix(e, "subpicture/") &&
                              strcmp(e, "video/x-dvd-subpicture")))
    {
        return FALSE;
    }
    return !GsubEnabled() || !strcmp(e, "S_GRAPHIC/XSUB") || !g_str_has_prefix(e, "S_GRAPHIC/");
}

static gchar* TracksListLine(const char type, const TrackDescription_t *pTracks, const int num)
{
    GString *out = g_string_new(NULL);
    int i = 0, listed = 0;
    g_string_append_printf(out, "{\"%c_l\": [", type);
    for (i = 0; i < num; ++i)
    {
        if (TrackHidden(type, &pTracks[i]))
        {
            continue;
        }
        g_autofree gchar *e = json_escape(pTracks[i].Encoding);
        g_autofree gchar *n = json_escape(LanguageCode(pTracks[i].Name));
        g_string_append_printf(out, "%s{\"id\":%d,\"e\":\"%s\",\"n\":\"%s\"%s}", (0 < listed) ? ", " : "", pTracks[i].Id, e, n,
                               pTracks[i].Extra ? pTracks[i].Extra : "");
        ++listed;
    }
    g_string_append(out, "]}");
    return g_string_free(out, FALSE);
}

static void SendExternalVideo(const gchar *line)
{
    static int fd = -1;
    struct sockaddr_un addr;

    if (fd < 0)
    {
        fd = socket(AF_UNIX, SOCK_DGRAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
        if (fd < 0)
            return;
    }
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    strncpy(addr.sun_path, EXTERNAL_VIDEO_SOCKET, sizeof(addr.sun_path) - 1);
    /* without enigma2 listening it goes nowhere */
    (void)sendto(fd, line, strlen(line), 0, (struct sockaddr *)&addr, sizeof(addr));
}

/* the line with every "br" value taken out */
static gchar *LineWithoutBitrate(const gchar *line)
{
    GString *out = g_string_new(NULL);
    const gchar *p = line;
    const gchar *q;
    while (NULL != (q = strstr(p, "\"br\":")))
    {
        g_string_append_len(out, p, (gssize)(q + 5 - p));
        p = q + 5;
        while (*p >= '0' && *p <= '9')
        {
            ++p;
        }
    }
    g_string_append(out, p);
    return g_string_free(out, FALSE);
}

/* send a track line; unless asked for it, only when it changed - a new
 * bitrate alone at most once a minute (hlsdemux posts one per fragment, the
 * lines went out every 30 ms; every 10 s was still 177 lines in 10 min) */
static void TrackLineSend(const int slot, gchar *line, const gboolean force)
{
    static gint64 sent_at[TRACK_LINE_NUM];
    gboolean send = force || g_strcmp0(line, g_track_lines[slot]);
    if (send && !force && g_track_lines[slot])
    {
        gchar *a = LineWithoutBitrate(line);
        gchar *b = LineWithoutBitrate(g_track_lines[slot]);
        if (!strcmp(a, b) && g_get_monotonic_time() - sent_at[slot] < 60 * G_USEC_PER_SEC)
        {
            send = FALSE;
        }
        g_free(a);
        g_free(b);
    }
    if (send)
    {
        sent_at[slot] = g_get_monotonic_time();
        fprintf(stderr, "%s\n", line);
        if (g_str_has_prefix(line, "{\"v_c\""))
            SendExternalVideo(line);
        g_free(g_track_lines[slot]);
        g_track_lines[slot] = line;
    }
    else
    {
        g_free(line);
    }
}

/*
 * Read all tracks again and report what changed. Called on ASYNC_DONE, when
 * playbin/dashdemux announce new streams, caps or tags, and a few times
 * after the start - a stream is often not complete at the first ASYNC_DONE
 * (growing ifd:// file, sinks that preroll without data), and before this
 * the tracks were only read then and never again.
 * A track chosen before the list was known (-i, or "a<N>" too early) is
 * selected once the list is there.
 */
void TracksRefresh(void)
{
    int wanted = -1;

    wanted = (0 == g_audio_num) ? g_audio_idx : -1;
    FillAudioTracks();
    /* an empty list is no news (pads without caps for a moment, after EOS) */
    /* also while a frame probe (audioinfo.c) still learns the real values:
     * the first list a front end shows has them (at most AI_WAIT_MS) */
    if (g_audio_num > 0 && (!TrackListReady(g_audio_num, g_audio_total, &g_audio_partial_since) || AudioInfoPending()))
    {
        /* look again soon: not every stream says that it got its caps */
        if (0 == g_tracks_retry_at)
        {
            g_tracks_retry_step = 250;
            g_tracks_retry_at = g_get_monotonic_time() / 1000 + g_tracks_retry_step;
        }
    }
    else if (g_audio_num > 0)
    {
        TrackLineSend(TRACK_LINE_A_L, TracksListLine('a', g_audio_tracks, g_audio_num), FALSE);
        GetCurrentTrack("current-audio", &g_audio_idx);
        if (g_audio_wanted_pos >= 0)
        {
            /* -i: the position in the list, now that it is known */
            wanted = backend_track_id_at('a', g_audio_wanted_pos);
            if (wanted < 0)
            {
                /* no track at that position: the answer -i could not give */
                fprintf(stderr, "{\"a_s\":{\"id\":%d,\"sts\":-1}}\n", g_audio_wanted_pos);
            }
            g_audio_wanted_pos = -1;
        }
        if (wanted >= 0 && wanted != g_audio_idx)
        {
            backend_set_track('a', wanted);
        }
        ReportCurrentTrack('a', FALSE);
    }

    wanted = (0 == g_subtitle_num) ? g_subtitle_idx : -1;
    FillSubtitlesTracks();
    if (g_subtitle_num > 0 && !TrackListReady(g_subtitle_num, g_subtitle_total, &g_subtitle_partial_since))
    {
        if (0 == g_tracks_retry_at)
        {
            g_tracks_retry_step = 250;
            g_tracks_retry_at = g_get_monotonic_time() / 1000 + g_tracks_retry_step;
        }
    }
    else if (g_subtitle_num > 0)
    {
        TrackLineSend(TRACK_LINE_S_L, TracksListLine('s', g_subtitle_tracks, g_subtitle_num), FALSE);
        GetCurrentTrack("current-text", &g_subtitle_idx);
        if (wanted >= 0 && wanted != g_subtitle_idx)
        {
            backend_set_track('s', wanted);
        }
        ReportCurrentTrack('s', FALSE);
    }

    FillVideoTracks();
    if (g_video_num > 0 && isPlaybin3() &&
        !TrackListReady(g_video_tracks[0].width > 0 ? 1 : 0, 1, &g_video_partial_since))
    {
        /* a size of 0 is no news: the parsed caps come a moment later */
        if (0 == g_tracks_retry_at)
        {
            g_tracks_retry_step = 250;
            g_tracks_retry_at = g_get_monotonic_time() / 1000 + g_tracks_retry_step;
        }
    }
    else if (g_video_num > 0)
    {
        ReportCurrentTrack('v', FALSE);
    }
}

/* the stream runs: look at the tracks again 0.5, 1.5, 3.5, ... 31.5 s later */
void TracksStartRetries(void)
{
    g_tracks_retry_step = 500;
    g_tracks_retry_at = g_get_monotonic_time() / 1000 + g_tracks_retry_step;
}

/* main loop, after the bus messages */
void TracksPoll(void)
{
    gboolean due = g_atomic_int_compare_and_exchange(&g_tracks_dirty, 1, 0);
    if (g_tracks_retry_at > 0)
    {
        gint64 now = g_get_monotonic_time() / 1000;
        if (now >= g_tracks_retry_at)
        {
            due = TRUE;
            g_tracks_retry_step *= 2;
            g_tracks_retry_at = (g_tracks_retry_step <= 16000) ? now + g_tracks_retry_step : 0;
        }
    }
    if (due && g_gst_playbin && g_playback_info.isPlaying)
    {
        TracksRefresh();
        /* no length at the start (no duration message): ask again while
         * the tracks are read again */
        if (g_duration <= 0)
        {
            backend_query_duration(NULL);
        }
    }
}

TrackDescription_t* backend_get_tracks_list(const char type, int *num)
{
    int localNum = 0;
    int slot = TRACK_LINE_A_L;
    TrackDescription_t *pTracks = NULL;
    if ('a' == type)
    {
        FillAudioTracks();
        pTracks = g_audio_tracks;
        localNum = g_audio_num;
    }
    else if ('s' == type)
    {
        FillSubtitlesTracks();
        pTracks = g_subtitle_tracks;
        localNum = g_subtitle_num;
        slot = TRACK_LINE_S_L;
    }

    if (NULL != num)
    {
        *num = localNum;
    }

    if ('a' == type || 's' == type)
    {
        TrackLineSend(slot, TracksListLine(type, pTracks, localNum), TRUE);
    }

    return pTracks;
}

static TrackDescription_t* ReportCurrentTrack(const char type, gboolean force)
{
    int idx = -1;
    int num = 0;
    int slot = TRACK_LINE_V_C;
    TrackDescription_t *pTracks = NULL;

    TrackDescription_t *track = NULL;
    if ('a' == type)
    {
        pTracks = g_audio_tracks;
        idx     = GetCurrentTrack("current-audio", &g_audio_idx);
        num     = g_audio_num;
        slot    = TRACK_LINE_A_C;
    }
    else if ('s' == type)
    {
        pTracks = g_subtitle_tracks;
        idx     = g_cc_enabled ? CC_TRACK_ID : GetCurrentTrack("current-text", &g_subtitle_idx);
        num     = g_subtitle_num;
        slot    = TRACK_LINE_S_C;
    }
    else if ('v' == type)
    {
        pTracks = g_video_tracks;
        idx     = GetCurrentTrack("current-video", &g_video_idx);
        num     = g_video_num;
    }

    if (idx >= 0 && NULL != pTracks)
    {
        /* the lists skip streams without caps, so the playbin index is not
         * always the position in the list */
        int i;
        for (i = 0; i < num; ++i)
        {
            if (pTracks[i].Id == idx)
            {
                track = &pTracks[i];
                break;
            }
        }
    }

    if (NULL != track)
    {
        g_autofree gchar *e = json_escape(track->Encoding);
        g_autofree gchar *n = json_escape(LanguageCode(track->Name));
        gchar *line = NULL;
        if ('a' == type || 's' == type)
        {
            line = g_strdup_printf("{\"%c_%c\":{\"id\":%d,\"e\":\"%s\",\"n\":\"%s\"%s}}", type, 'c', track->Id , e, n,
                                   track->Extra ? track->Extra : "");
        }
        else
        {
            /* video: only the current track has a line */
            line = g_strdup_printf("{\"%c_%c\":{\"id\":%d,\"e\":\"%s\",\"n\":\"%s\",\"w\":%d,\"h\":%d,\"f\":%u,\"p\":%d%s}}", type, 'c', track->Id , e, n, track->width, track->height, track->frame_rate, track->progressive,
                                   track->Extra ? track->Extra : "");
        }
        TrackLineSend(slot, line, force);
    }
    else if (force)
    {
        /* asked for (ac / sc / vc) but there is none: an answer with id -1,
         * as exteplayer3 gives it (an audio-only stream has no video) */
        if ('v' == type)
        {
            fprintf(stderr, "{\"v_c\":{\"id\":-1,\"e\":\"\",\"n\":\"\",\"w\":-1,\"h\":-1,\"f\":0,\"p\":-1}}\n");
        }
        else
        {
            fprintf(stderr, "{\"%s\":{\"id\":-1,\"e\":\"\",\"n\":\"\"}}\n", ('a' == type) ? "a_c" : "s_c");
        }
    }
    return track;
}

TrackDescription_t* backend_get_current_track(const char type)
{
    return ReportCurrentTrack(type, TRUE);
}

/* a subtitle track of the list that is a CEA-608 stream of its own (not
 * the captions of the video, CC_TRACK_ID) */
static gboolean IsCcStreamTrack(const int id)
{
    int i;
    if (CC_TRACK_ID == id)
    {
        return FALSE;
    }
    for (i = 0; g_subtitle_tracks && i < g_subtitle_num; ++i)
    {
        if (g_subtitle_tracks[i].Id == id)
        {
            return !g_strcmp0(g_subtitle_tracks[i].Encoding, "S_TEXT/EIA608");
        }
    }
    return FALSE;
}

/* the id of the track at position pos of the a_l / s_l list ("ai1" /
 * "si1" of exteplayer3), -2 if there is none */
int backend_track_id_at(const char type, const int pos)
{
    TrackDescription_t *tracks = ('a' == type) ? g_audio_tracks : g_subtitle_tracks;
    int num = ('a' == type) ? g_audio_num : g_subtitle_num;
    if (num <= 0)
    {
        if ('a' == type)
        {
            FillAudioTracks();
        }
        else
        {
            FillSubtitlesTracks();
        }
        tracks = ('a' == type) ? g_audio_tracks : g_subtitle_tracks;
        num = ('a' == type) ? g_audio_num : g_subtitle_num;
    }
    /* no index from the command: walk the list as a_l / s_l show it */
    for (int i = 0, listed = 0; tracks && i < num; ++i)
    {
        if (TrackHidden(type, &tracks[i]))
        {
            continue;
        }
        if (listed++ == pos)
        {
            return tracks[i].Id;
        }
    }
    return -2;
}

int backend_set_track(const char type, const int id)
{
    int ret = -1;
    if ('a' == type)
    {
        /* a track of its own replaces a position of -i still waiting */
        g_audio_wanted_pos = -1;
        ret = SelectAudioTrack(id);
    }
    else if ('s' == type && id < 0)
    {
        /* off: the closed captions and the pipeline's text stream */
        CcEnable(FALSE);
        CcStreamSelect(FALSE);
        g_subtitle_idx = -1;
        if (isPlaybin() && !SettledInPlaying())
        {
            /* "current-text" -1 waits for PLAYING as a switch does
             * (SelectSubtitleTrack); a switch still waiting is replaced -
             * it turned the old choice on again in PLAYING */
            g_text_switch_deferred = -1;
        }
        else
        {
            g_text_switch_deferred = -2;
            TextStreamOff();
        }
        ret = 0;
    }
    else if ('s' == type)
    {
        int i;
        for (i = 0; CC_TRACK_ID != id && g_subtitle_tracks && i < g_subtitle_num; ++i)
        {
            if (g_subtitle_tracks[i].Id == id && TrackHidden('s', &g_subtitle_tracks[i]))
            {
                /* not in s_l (a picture subtitle without -G, XSUB) */
                return -1;
            }
        }
        ret = SelectSubtitleTrack(id);
        if (0 == ret)
        {
            /* a CEA-608 subtitle stream (MOV c608) goes through the closed
             * caption decoder */
            CcStreamSelect(IsCcStreamTrack(id));
        }
    }
    return ret;
}

/* -i <n>: the audio track at position n of a_l, as "ai<n>". Before the list
 * is known (the start) the position is kept and taken by TracksRefresh; until
 * then it stands in for the id - the DASH pipeline and playbin3 take the
 * set / stream when they start, the list is in that order there. */
int backend_set_track_at(const char type, const int pos)
{
    int id;
    int ret;
    if ('a' != type || pos < 0)
    {
        return -1;
    }
    id = backend_track_id_at(type, pos);
    if (id >= 0)
    {
        return backend_set_track(type, id);
    }
    if (g_audio_num > 0)
    {
        /* the list is there, without that position */
        return -1;
    }
    ret = backend_set_track(type, pos);
    if (0 == ret)
    {
        g_audio_wanted_pos = pos;
    }
    return ret;
}
