/*
 * Tracks: the audio / video / subtitle lists and the current tracks as
 * JSON, the switches, playbin3's stream collection.
 */
#include "backend-internal.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>

/* enigma2 follows the video of players outside its services here, e.g. for
 * the automatic resolution */
#define EXTERNAL_VIDEO_SOCKET "/var/run/video.socket"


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
    g_video_sink_inf.frame_rate = framerate;
    if(pVidTrack)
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
 * applied on the next PLAYING (TracksApplyDeferred), -2 = none */
static int g_audio_switch_deferred = -2;
static int g_text_switch_deferred = -2;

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
/* idx: the playbin audio stream (what its frames said, audioinfo.c), -1 none */
static gchar *AudioExtra(const GstStructure *s, GstTagList *tags, int idx)
{
    gint channels = 0;
    gint rate = 0;
    gint bps = 0;
    const gchar *format = s ? gst_structure_get_string(s, "format") : NULL;
    gchar *title = TagString(tags, GST_TAG_TITLE);
    gchar *codec = TagString(tags, GST_TAG_AUDIO_CODEC);
    const gchar *desc = AudioDescription(s);
    const gchar *tagDesc = NULL;
    gboolean decoded = FALSE;
    g_autofree gchar *et = json_escape(title ? title : "");
    gchar *ed = NULL;
    gchar *out = NULL;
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
        /* Atmos, the DTS profile, the channels behind a 5.1 core */
        const char *aiDesc = NULL;
        guint aiChannels = 0;
        AudioInfoGet(idx, &aiDesc, &aiChannels);
        if (aiDesc)
        {
            g_free(ed);
            ed = json_escape(aiDesc);
        }
        if ((gint)aiChannels > channels)
        {
            channels = (gint)aiChannels;
        }
    }
    out = g_strdup_printf(",\"c\":%d,\"d\":\"%s\",\"t\":\"%s\",\"sr\":%d,\"br\":%u,\"cl\":\"%s\",\"bps\":%d",
                          channels, ed, et, rate, TagBitrate(tags), ChannelLayout(channels), bps);
    g_free(title);
    g_free(codec);
    g_free(ed);
    return out;
}

/* colorimetry "range:matrix:transfer:primaries" (numbers) or a name:
 * transfer 14 SMPTE 2084 (PQ), 15 ARIB STD-B67 (HLG), 11/13 BT.2020;
 * primaries 9 BT.2020, 1 BT.709 */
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
        *primaries = (9 == prim) ? "bt2020" : (1 == prim) ? "bt709" : "";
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
    gchar *pr = NULL;
    gchar *epr = NULL;
    gchar *out = NULL;
    if (s)
    {
        gst_structure_get_fraction(s, "pixel-aspect-ratio", &parN, &parD);
        Colorimetry(gst_structure_get_string(s, "colorimetry"), &hdr, &primaries, &transfer);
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
        /* nothing in the caps (HEVC without a parser in front of the sink):
         * what the SEI of the stream said (closedcaptions.c) */
        if (0 == hdr && g_atomic_int_get(&g_bitstream_hdr))
        {
            hdr = g_atomic_int_get(&g_bitstream_hdr);
            primaries = "bt2020";
            transfer = (2 == hdr) ? "arib-std-b67" : "smpte2084";
        }
        if (!gst_structure_get_int(s, "bit-depth-luma", &bd) && profile)
        {
            /* main-10, high-10, main-12, ... */
            bd = strstr(profile, "12") ? 12 : strstr(profile, "10") ? 10 : 8;
        }
    }
    pr = (profile && level) ? g_strdup_printf("%s@%s", profile, level) : g_strdup(profile ? profile : "");
    epr = json_escape(pr);
    out = g_strdup_printf(",\"an\":%d,\"ad\":%d,\"hdr\":%d,\"pr\":\"%s\",\"bd\":%d,\"br\":%u,\"dv\":0,\"cr\":\"%s\",\"tc\":\"%s\"",
                          parN, parD, hdr, epr, bd, TagBitrate(tags), primaries, transfer);
    g_free(pr);
    g_free(epr);
    return out;
}

/* ",\"f\":0,\"t\":..": GStreamer has no forced flag of its own */
static gchar *SubtitleExtra(GstTagList *tags)
{
    gchar *title = TagString(tags, GST_TAG_TITLE);
    g_autofree gchar *et = json_escape(title ? title : "");
    gchar *out = g_strdup_printf(",\"f\":0,\"t\":\"%s\"", et);
    g_free(title);
    return out;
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
    int i;
    for (i = 0; i < TRACK_LINE_NUM; ++i)
    {
        g_free(g_track_lines[i]);
        g_track_lines[i] = NULL;
    }
    g_atomic_int_set(&g_tracks_dirty, 0);
    g_tracks_retry_at = 0;
    g_tracks_retry_step = 0;
    g_audio_total = 0;
    g_audio_partial_since = 0;
    g_subtitle_total = 0;
    g_subtitle_partial_since = 0;
    g_video_sink_inf.width = 0;
    g_video_sink_inf.height = 0;
    g_video_sink_inf.frame_rate = 0;
    g_video_sink_inf.progressive = -1;
    Pb3Reset();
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
/* stream id -> language: the manifest language (DASH lang, HLS EXT-X-MEDIA)
 * is in the first tags of a stream only, decodebin3 replaces them with the
 * parser tags once the stream plays */
static GHashTable *g_pb3_lang = NULL;

void Pb3Reset(void)
{
    if (g_pb3_lang)
    {
        g_hash_table_destroy(g_pb3_lang);
        g_pb3_lang = NULL;
    }
    if (g_pb3_collection)
    {
        gst_object_unref(g_pb3_collection);
        g_pb3_collection = NULL;
    }
    if (g_pb3_selected)
    {
        g_ptr_array_free(g_pb3_selected, TRUE);
        g_pb3_selected = NULL;
    }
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
        if (g_pb3_collection)
        {
            gst_object_unref(g_pb3_collection);
        }
        g_pb3_collection = collection;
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
    TracksMarkDirty();
}

/* the tracks of a type from the collection; caps and tags may be NULL */
static int Pb3Fill(GstStreamType type, TrackDescription_t **tracks)
{
    int n = Pb3Count(type);
    int i;
    *tracks = g_new0(TrackDescription_t, n > 0 ? n : 1);
    for (i = 0; i < n; ++i)
    {
        GstStream *s = Pb3Stream(type, i);
        GstCaps *caps = gst_stream_get_caps(s);
        GstTagList *tags = gst_stream_get_tags(s);
        const GstStructure *str = (caps && gst_caps_get_size(caps) > 0) ? gst_caps_get_structure(caps, 0) : NULL;
        TrackDescription_t *t = &(*tracks)[i];
        gchar *lang = NULL;
        gchar *codec = NULL;
        const gchar *codecTag = (type == GST_STREAM_TYPE_AUDIO) ? GST_TAG_AUDIO_CODEC :
                                (type == GST_STREAM_TYPE_TEXT) ? GST_TAG_SUBTITLE_CODEC : GST_TAG_VIDEO_CODEC;
        t->Id = i;
        t->progressive = -1;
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
        SetStr(&(t->Name), lang ? lang : "und");
        SetStr(&(t->Encoding), (type == GST_STREAM_TYPE_VIDEO || !codec) ? (str ? gst_structure_get_name(str) : "unknown") : codec);
        if (type == GST_STREAM_TYPE_AUDIO)
        {
            t->Extra = AudioExtra(str, tags, -1);
        }
        else if (type == GST_STREAM_TYPE_TEXT)
        {
            t->Extra = SubtitleExtra(tags);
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
        if (tags)
        {
            gst_tag_list_unref(tags);
        }
        if (caps)
        {
            gst_caps_unref(caps);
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

static int SelectSubtitleTrack(unsigned int i)
{
    int ret = -1;
    if (CC_TRACK_ID == i)
    {
        /* the closed captions of the video: playbin's text stream off */
        if (!isPlaybin() || !CcAvailable())
        {
            return -1;
        }
        g_object_set(G_OBJECT(g_gst_playbin), "current-text", -1, NULL);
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
        /* no flush seek needed: playbin3 switches on its own */
        ret = Pb3Select(GST_STREAM_TYPE_TEXT, (int)i);
        if (0 == ret)
        {
            g_subtitle_idx = (int)i;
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
        /* the collection names every stream at once */
        g_audio_num = Pb3Fill(GST_STREAM_TYPE_AUDIO, &g_audio_tracks);
        g_audio_total = g_audio_num;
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
#if GST_VERSION_MAJOR < 1
        GstCaps* caps = gst_pad_get_negotiated_caps(pad);
#else
        GstCaps* caps = gst_pad_get_current_caps(pad);
#endif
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
#if GST_VERSION_MAJOR < 1
        if (tags && gst_is_tag_list(tags))
#else
        if (tags && GST_IS_TAG_LIST(tags))
#endif
        {
            if (gst_tag_list_get_string(tags, GST_TAG_AUDIO_CODEC, &g_codec))
            {
                SetStr(&(track->Encoding), (char *)g_codec);
                g_free(g_codec);
            }
            if (gst_tag_list_get_string(tags, GST_TAG_LANGUAGE_CODE, &g_lang))
            {
                SetStr(&(track->Name), (char *)g_lang);
                g_free(g_lang);
            }
        }
        track->Extra = AudioExtra(caps ? gst_caps_get_structure(caps, 0) : NULL,
                                  (tags && GST_IS_TAG_LIST(tags)) ? tags : NULL, i);
        if (tags && GST_IS_TAG_LIST(tags))
        {
            gst_tag_list_free(tags);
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
        g_video_num = Pb3Fill(GST_STREAM_TYPE_VIDEO, &g_video_tracks);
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
#if GST_VERSION_MAJOR < 1
                GstCaps* caps = gst_pad_get_negotiated_caps(videopad);
#else
                GstCaps* caps = gst_pad_get_current_caps(videopad);
#endif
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

    /* what the sink reported wins: it shows what is really decoded */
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
            if (g_video_sink_inf.frame_rate > 0)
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

static void FillSubtitlesTracks(void)
{
    gint i = 0;
    gint n_subtitles = 0;

    TracksFree(&g_subtitle_tracks, &g_subtitle_num);

    if (isPlaybin3())
    {
        g_subtitle_num = Pb3Fill(GST_STREAM_TYPE_TEXT, &g_subtitle_tracks);
        g_subtitle_total = g_subtitle_num;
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
        track->Extra = SubtitleExtra((tags && GST_IS_TAG_LIST(tags)) ? tags : NULL);
        if (tags && GST_IS_TAG_LIST(tags))
        {
            if (gst_tag_list_get_string(tags, GST_TAG_SUBTITLE_CODEC, &g_codec))
            {
                SetStr(&(track->Encoding), (char *)g_codec);
                g_free(g_codec);
            }
            if (gst_tag_list_get_string(tags, GST_TAG_LANGUAGE_CODE, &g_lang))
            {
                SetStr(&(track->Name), (char *)g_lang);
                g_free(g_lang);
            }
            gst_tag_list_free(tags);
        }
        if (caps)
        {
            gst_caps_unref(caps);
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
        TrackDescription_t *track = &g_subtitle_tracks[j];
        track->Id = CC_TRACK_ID;
        SetStr(&(track->Encoding), "CEA-608");
        SetStr(&(track->Name), "CC1");
        ++j;
        ++n_subtitles;
    }
    g_subtitle_num = j;
    g_subtitle_total = n_subtitles;
}

static gchar* TracksListLine(const char type, const TrackDescription_t *pTracks, const int num)
{
    GString *out = g_string_new(NULL);
    int i = 0;
    g_string_append_printf(out, "{\"%c_l\": [", type);
    for (i = 0; i < num; ++i)
    {
        g_autofree gchar *e = json_escape(pTracks[i].Encoding);
        g_autofree gchar *n = json_escape(pTracks[i].Name);
        g_string_append_printf(out, "%s{\"id\":%d,\"e\":\"%s\",\"n\":\"%s\"%s}", (0 < i) ? ", " : "", pTracks[i].Id, e, n,
                               pTracks[i].Extra ? pTracks[i].Extra : "");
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

/* send a track line; unless asked for it, only when it changed */
static void TrackLineSend(const int slot, gchar *line, const gboolean force)
{
    if (force || g_strcmp0(line, g_track_lines[slot]))
    {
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
    if (g_audio_num > 0 && !TrackListReady(g_audio_num, g_audio_total, &g_audio_partial_since))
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
    if (g_video_num > 0)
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
        g_autofree gchar *n = json_escape(track->Name);
        gchar *line = NULL;
        if ('a' == type || 's' == type)
        {
            line = g_strdup_printf("{\"%c_%c\":{\"id\":%d,\"e\":\"%s\",\"n\":\"%s\"%s}}", type, 'c', track->Id , e, n,
                                   track->Extra ? track->Extra : "");
        }
        else // video
        {
            // information about only current video track will be stored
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

int backend_set_track(const char type, const int id)
{
    int ret = -1;
    if ('a' == type)
    {
        ret = SelectAudioTrack(id);
    }
    else if ('s' == type && id < 0)
    {
        /* off: the closed captions and playbin's text stream */
        CcEnable(FALSE);
        if (isPlaybin())
        {
            g_object_set(G_OBJECT(g_gst_playbin), "current-text", -1, NULL);
        }
        g_subtitle_idx = -1;
        ret = 0;
    }
    else if ('s' == type)
    {
        ret = SelectSubtitleTrack(id);
    }
    return ret;
}
