/*
 * Copyright (C) 2008 Felipe Contreras.
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 2 of the License, or
 * (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program; if not, write to the Free Software
 * Foundation, Inc., 59 Temple Place, Suite 330, Boston, MA  02111-1307  USA
 */

/*
Based on:
- https://github.com/sreerenjb/gstplayer/blob/master/gst-backend.c
- https://github.com/OpenViX/enigma2/blob/master/lib/service/servicemp3.cpp
*/

#include "backend-internal.h"
#include "position.h"
#include <signal.h>
#include <stdlib.h>
#include <unistd.h>
#include <errno.h>
#include <string.h>
#include <glib-object.h>
#include <sys/time.h>
#include <stdio.h>
#include <sys/types.h>
#include <fcntl.h>
#include <ctype.h>
#include <sys/ioctl.h>

GstElement *g_gst_playbin = NULL;
static GstElement *g_dvbAudioSink   = NULL;
static GstElement *g_dvbVideoSink   = NULL;
static GstElement *g_subsink = NULL;
static GstElement *g_gstIFDSrc   = NULL;
static GstSeekFlags g_seek_flags  = GST_SEEK_FLAG_FLUSH | GST_SEEK_FLAG_KEY_UNIT;
#ifdef PLATFORM_I686
static GstPlayFlags g_playbin_flags = ( GST_PLAY_FLAG_VIDEO | GST_PLAY_FLAG_AUDIO );
#else
static GstPlayFlags g_playbin_flags = ( GST_PLAY_FLAG_VIDEO | GST_PLAY_FLAG_AUDIO | GST_PLAY_FLAG_NATIVE_VIDEO); /* 0x43; TEXT only with -e */
#endif

PlaybackInfo_t g_playback_info;

static gboolean g_is_local_file = 0;
gint64  g_duration = 0;
static gchar  *g_filename = NULL;
/* the first URI when playbin plays its redirect target (DrmPrepare) */
static gchar  *g_restart_uri = NULL;
/* -x: the uri of the separate sound stream (suburi), NULL without */
static gchar  *g_audio_uri = NULL;
static gchar  *g_download_buffer_path = NULL;
static StrPair_t **g_ptr_http_header_fields = NULL;
static gint g_sfd = -1;     /* Used to wake up main loop when new message in the gst bus is available (atomic) */
static int g_fileFd = -1;
static guint64 g_iptv_download_timeout = 0;
static gboolean g_is_live = TRUE;

gint64 g_last_pos_ms = -1;         /* last position, or the target of a seek */

static gint64 g_seek_busy_since = 0;      /* ms, getTimestamp() */
/* a flush seek counts as done after this at the latest (ms): the dvb sinks
 * preroll without ASYNC_DONE */
#define SEEK_BUSY_MAX_MS 3000
/* souphttpsrc as servicemp3 and the DASH pipeline set it */
#define HTTP_TIMEOUT_S ((guint)60)
#define HTTP_RETRIES ((gint)20)
static int g_seek_pending_after = 0;
/* counts the flush seeks (doSeek, atomic): an EOS posted before the last
 * one (marked in gstBusSyncHandler) is of the data the seek flushed */
static gint g_seek_gen = 0;
/* the generation of the last seek that went out (main thread): an EOS
 * stamped before it is ignored; a failed seek does not move it, the EOS
 * of the data that plays on still ends the stream */
static gint g_eos_accept_from = 0;
static GQuark g_eos_gen_quark;


/* PLAYBACK_OPEN sts 0 was sent: the first preroll of the stream (a restart
 * after a stream error does not send it again) */
static gboolean g_open_sent = FALSE;
/* a fatal GST_ERROR went out: later errors are warnings */
static gboolean g_fatal_sent = FALSE;
/* the stop of a stream that has not opened yet (q while opening): 1 s for
 * the state change, then the process ends with 11 like exteplayer3 */
static volatile sig_atomic_t g_stop_opening = 0;

static gint64 g_wind_start_ms = 0;        /* position when it started */
static gint64 g_wind_t0 = 0;              /* getTimestamp() when it started */
static gint64 g_wind_last_tick = 0;
static gint64 g_wind_target_ms = 0;

/* restart after a stream error (recoverTick): the arguments of the start */
static int g_recover_count = 0;
static struct
{
    gboolean set;
    gchar *path;
    guint64 ringSize;
    gint64 duration;
    gint size;
    StrPair_t **headers;
    gchar *vsink;
    gchar *asink;
    gboolean subtitles;
} g_play_args;
/* doSeek / backend_seek_absolute_snap "after": 0 the keyframe before, 1 the
 * one after, SEEK_SNAP_NEAREST the nearest */
#define SEEK_SNAP_NEAREST 2
static gboolean doSeek(gint64 time_nanoseconds, const int after, const gboolean trick);
static gboolean seekTracked(gint64 time_nanoseconds, const int after);
static void seekDone(void);
static gboolean dashSinksReady(void);
static gboolean hasFactory(const gchar *name);
static void dashPlayWaitTick(void);
/* the DASH pipeline got the pads of a new period (it links only those of the
 * first one); the restart after its error plays the MPD with playbin3 */
static gboolean g_dash_new_period = FALSE;
static gboolean g_dash_pb3_fallback = FALSE;
/* -x: the video is WebM (DrmPairMpd) - played with playbin3 */
static gboolean g_webm_pair = FALSE;
static void windStop(const gboolean seekBack);
static void windTick(void);
static void pauseCheck(void);
static void recoverTick(void);
static gboolean eosWaitStart(void);
static void eosWaitTick(void);

/* --start: seek there at the first preroll, before PLAYING (0: none) */
static double g_start_sec = 0.0;

/* tsdemux reading a local file: the dvb sinks take the whole file within a
 * second, the demuxer is at EOS long before the picture. A flush seek after
 * that finds no PCR any more: every PTS unknown, the stream plays on from
 * where it was or stalls (all TS files with playbin, gstplayer of the image
 * the same). Such a seek goes through READY - the demuxer scans the file
 * again - and is done after the preroll, like --start */
static gint g_ts_demux_eos = 0;
static double g_ts_reseek_sec = -1.0;
static int g_ts_reseek_after = 0;
static gint g_ts_reseek_audio = -1;   /* playbin's current-audio before READY */
static gboolean g_reseeking = FALSE; /* the seek after that READY start (no READY again) */

/* c_l: the last chapter list (TOC), sent again on "cl" */
static gchar *g_chapters_line = NULL;

/* m_t: title / artist of an audio-only stream (radio: ICY StreamTitle) */
static gchar *g_radio_title = NULL;
static gchar *g_radio_artist = NULL;
static gchar *g_radio_line = NULL;

static struct
{
    gint64 check_timestamp;
    gint64 decoder_time;
    gint64 playbin_time;
} g_eos_fix;

/* EOS of the pipeline while the decoder still plays (eosWaitTick): the
 * dvb sinks post it as soon as the driver says its buffer ran empty, and a
 * file whose rest fits into the decoder buffer (a seek near the end, raw
 * AC-3, HE-AAC) got it seconds early - the player stopped while the sound
 * still played. The end then comes once the decoder time stands still. */
typedef struct
{
    gboolean active;
    gint64 since;          /* getTimestamp() of the EOS */
    gint64 moved_at;       /* getTimestamp() when the decoder time last moved */
    gint64 decoder_time;   /* last decoder time (ns) */
    gint64 max_wait;       /* ms: the rest of the stream + a margin */
} EosWait_t;

/* the state of one stream: playStateReset() starts each stream with it */
typedef struct
{
    /* buffering of a network stream (playbin queue2): the start waits for 100 %;
     * then paused only when the buffer is empty (not without a length: see
     * noLength), playing again at 100 % - unless the user paused meanwhile */
    gboolean buffering; /* below 100 % now */
    gboolean buffer_paused; /* paused by the buffering, not by "p" */
    gint buffer_ignore; /* messages after a resume that cannot pause */
    /* the queue that reported an empty buffer (only compared, never used)
     * and since when (getTimestamp(), 0 none): it pauses the stream only
     * when it stays empty (bufferPauseTick), it alone ends the pause */
    gconstpointer buffer_low_src;
    gint64 buffer_low_since;
    /* a seek went to g_last_pos_ms and the decoder has not played from there
     * yet (while paused it keeps the old time) */
    gboolean seek_target_pending;
    /* the decoder time came close to the pipeline's once: until then a decoder
     * time far ahead is the one of the stream played before (it keeps it into
     * the first seconds of playing, not only the preroll) */
    gboolean dec_synced;
    gint64 dec_wait_since;
    /* playbin3: the decoder counts again from about 0 after a seek, the target
     * of the last seek and the offset that makes it the position */
    gint64 seek_target_ms;
    gint64 pb3_offset_ms;
    /* flush seeks one at a time: a seek while the last one has not prerolled
     * yet waits and only the newest target is kept (stacked flush seeks can
     * deadlock, servicemp3 found the same) */
    gboolean seek_busy;
    double seek_pending_sec;
    /* "p" that did not take effect (PLAYING with PAUSED pending): checked once */
    gint64 pause_check_since;
    /* getTimestamp() of the user's "p", 0 = not paused (the resume after a long
     * pause seeks on sources that time out) */
    gint64 paused_at;
    /* fast forward / rewind as keyframe seeks on a timer (dvbmediasink has no
     * trick mode); 0 = off */
    int wind_speed;
    gint64 recover_at; /* getTimestamp() of the next restart, 0 none */
    gint64 recover_ok_since; /* playing without an error since */
    /* DASH pipeline: PLAYING waits for the sinks (getTimestamp() since, 0 none) */
    gint64 dash_play_wait_since;
    /* getTimestamp() of the first PLAYING of this stream (0: not yet) */
    gint64 first_play_at;
    /* the length last sent unasked (-1: none yet) */
    double length_sent;
    gboolean user_paused; /* "p" without "c" yet */
    gint buffer_reported; /* last PLAYBACK_BUFFERING percent */
    /* the buffer cannot pause this stream (live, no length, DASH) and it plays:
     * the final 100 % was sent, the levels after it are not reported */
    gboolean buffer_settled;
    gboolean buffer_live; /* the last buffering message was GST_BUFFERING_LIVE */
    gint64 br_reported_at;
    /* DASH audio switch: the bitrate probe waits for the new audio sink
     * (brDashAudioTick); the old sink was g_dvbAudioSink */
    gboolean br_audio_wait;
    gboolean br_audio_cached;
    /* a rate seek (slow motion) is in effect: 1.0 needs a seek back */
    gboolean rate_set;
    /* the TS seek through READY prerolled, its seek waits for PLAYING
     * (the audio stream is selected there first: reseekFinish) */
    gboolean reseek_wait_play;
    /* waiting for the decoder after an early EOS */
    EosWait_t eos_wait;
    /* HLS whose time stamps start later than 0: see position.c */
    gint hls; /* -1 not known yet, else an http(s) .m3u8 */
    gint64 start_offset_ms;
    gint64 offset_cand_ms;
    gint64 offset_cand_at;
    gboolean offset_done;
} PlayState;
#define PLAY_STATE_START ((PlayState){ .seek_target_ms = -1, .seek_pending_sec = -1.0, .length_sent = -1, .buffer_reported = -1, .hls = -1 })
static PlayState g_ps = { .seek_target_ms = -1, .seek_pending_sec = -1.0, .length_sent = -1, .buffer_reported = -1, .hls = -1 };

/* DASH pipeline: see DashState_t */
GMutex g_dash_lock;
DashState_t g_dash = { .audioLinked = -1 };

/* --playbin3: playbin3 (decodebin3, stream collections, hlsdemux2 /
 * dashdemux2 when installed) for every URI instead of playbin and the own
 * DASH pipeline */
static int g_use_pb3 = 0;    /* 0 playbin, 1 playbin3 (--playbin3) */
static gboolean g_is_pb3 = FALSE;

/* tracks.c uses playbin properties; the DASH pipeline is a plain GstPipeline */
gboolean isPlaybin(void)
{
    return (g_gst_playbin && !g_is_pb3 && g_object_class_find_property(G_OBJECT_GET_CLASS(g_gst_playbin), "n-audio")) ? TRUE : FALSE;
}

gboolean isPlaybin3(void)
{
    return (g_gst_playbin && g_is_pb3) ? TRUE : FALSE;
}

/* the own DASH pipeline (createDashPlaybackPipeline): neither playbin nor
 * playbin3 */
gboolean isDashPipeline(void)
{
    return (g_gst_playbin && !isPlaybin() && !isPlaybin3()) ? TRUE : FALSE;
}

/*
 * A stream without a length (HLS live playlist, TS over http) gets its data
 * only as fast as it plays: every buffering pause filled the queue to 100 %,
 * the hardware sinks took all of it at once and the next message paused
 * again - the picture stood. Such a stream waits for the buffer only before
 * the start; then the decoder's own buffer bridges a slow download.
 */
static gboolean noLength(void)
{
    gint64 duration = GST_CLOCK_TIME_NONE;
    if (!g_gst_playbin || !gst_element_query_duration(g_gst_playbin, GST_FORMAT_TIME, &duration))
    {
        return TRUE;
    }
    return duration <= 0;
}

/* a network VOD: its buffer level pauses it (busOnBuffering) */
static gboolean bufferCanPause(void)
{
    return !(g_ps.buffer_live || g_is_local_file || isDashPipeline() || noLength());
}

/*
 * PLAYING: a front end that shows the buffer level until 100 % (ServiceApp:
 * "Buffering n%" until evGstreamerPlayStarted) gets a final 100 % once the
 * stream plays without waiting for the buffer. A live stream never fills it:
 * the hardware sinks take the data as it comes (10 / 20 % on the box), or
 * the source sends no buffering messages at all. A network VOD below 100 %
 * reports its own 100 %, it pauses on an empty buffer.
 */
static void bufferingSettle(void)
{
    if (g_is_local_file)
    {
        return;
    }
    gboolean canPause = bufferCanPause();
    if (100 == g_ps.buffer_reported)
    {
        /* the start waited for 100 %: the drain into the sinks after it
         * (0 / 12 % on the box) is no longer reported either */
        g_ps.buffer_settled = !canPause;
        return;
    }
    if (g_ps.buffer_reported >= 0 && canPause)
    {
        return;
    }
    fprintf(stderr, "{\"PLAYBACK_BUFFERING\":{\"percent\":100}}\n");
    g_ps.buffer_reported = 100;
    g_ps.buffer_settled = !canPause;
}

/* the stream is an http(s) .m3u8 (the uri of playbin, asked once per stream) */
static gboolean isHlsUri(void)
{
    if (g_ps.hls < 0 && g_gst_playbin && g_object_class_find_property(G_OBJECT_GET_CLASS(g_gst_playbin), "current-uri"))
    {
        /* "uri" is the one of the next group: NULL once it plays (box) */
        g_autofree gchar *uri = NULL;
        g_object_get(g_gst_playbin, "current-uri", &uri, NULL);
        if (!uri)
        {
            g_object_get(g_gst_playbin, "uri", &uri, NULL);
        }
        if (uri)
        {
            g_autofree gchar *lower = g_ascii_strdown(uri, -1);
            g_ps.hls = (g_str_has_prefix(lower, "http://") || g_str_has_prefix(lower, "https://")) &&
                       NULL != strstr(lower, ".m3u8");
        }
    }
    return g_ps.hls > 0;
}


/* return monotonic timestamp in miliseconds (the wall clock jumps when the
 * box syncs its time, which made the EOS fix stop playback) */
static gint64 getTimestamp(void)
{
    return g_get_monotonic_time() / 1000;
}

/* GSTPLAYER2_POS_DEBUG set (any value): read once, asked on every query */
static gboolean PosDebug(void)
{
    static int on = -1;
    if (on < 0)
    {
        on = g_getenv("GSTPLAYER2_POS_DEBUG") ? 1 : 0;
    }
    return on ? TRUE : FALSE;
}

gchar *json_escape(const gchar *str)
{
    GString *out = NULL;
    g_autofree gchar *valid = NULL;
    size_t len;
    size_t i;

    if (NULL == str)
    {
        return g_strdup("");
    }
    if (!g_utf8_validate(str, -1, NULL))
    {
        /* tags of a broken file (Latin-1 titles): a JSON reader refuses
         * the whole line */
#if defined(GLIB_VERSION_2_52) && GLIB_VERSION_MAX_ALLOWED >= GLIB_VERSION_2_52
        valid = g_utf8_make_valid(str, -1);
#else
        GString *fix = g_string_new(NULL);
        const gchar *p = str;
        const gchar *bad = NULL;
        while (!g_utf8_validate(p, -1, &bad))
        {
            g_string_append_len(fix, p, bad - p);
            g_string_append_c(fix, '?');
            p = bad + 1;
        }
        g_string_append(fix, p);
        valid = g_string_free(fix, FALSE);
#endif
        str = valid;
    }

    len = strlen(str);
    out = g_string_sized_new(len + 8);
    for (i = 0; i < len; ++i)
    {
        const guchar c = (guchar)str[i];
        switch (c)
        {
            case '"':  g_string_append(out, "\\\""); break;
            case '\\': g_string_append(out, "\\\\"); break;
            case '\n': g_string_append(out, "\\n"); break;
            case '\r': g_string_append(out, "\\r"); break;
            case '\t': g_string_append(out, "\\t"); break;
            default:
                if (c < 0x20)
                {
                    g_string_append_printf(out, "\\u%04x", c);
                }
                else
                {
                    g_string_append_c(out, (gchar)c);
                }
                break;
        }
    }
    return g_string_free(out, FALSE);
}

/* GCompareFunc of gst_iterator_find_custom: the GValue of an element, the
 * type name (called through its own type, not a cast function pointer) */
static gint match_sinktype(gconstpointer value, gconstpointer typeName)
{
    GstElement *element = GST_ELEMENT_CAST(g_value_get_object((const GValue *)value));
    return strcmp(g_type_name(G_OBJECT_TYPE(element)), (const gchar *)typeName);
}

/* the dvb sinks found in the playbin go (another stream, a stop) */
static void dvbSinksForget(void)
{
    gst_clear_object(&g_dvbAudioSink);
    gst_clear_object(&g_dvbVideoSink);
}

static void InfoStructChanged(void);

void backend_send_playback_info(void)
{
    InfoStructChanged();
}

static void InfoStructChanged(void)
{
    PlaybackInfo_t *ptrP = &g_playback_info;

    /* one line in one piece: a streaming thread (GLib criticals, CENC
     * warnings) could write between the parts */
    flockfile(stderr);
    /* isSeeking, isCreationPhase, isVideo, isAudio, isSubtitle: the keys of
     * exteplayer3's line, never set by this player */
    fprintf(stderr, "{\"PLAYBACK_INFO\":{ \"isPlaying\":%s, \"isPaused\":%s, \"isForwarding\":%s, \"isSeeking\":false, \"isCreationPhase\":false,",
            DUMP_BOOL(ptrP->isPlaying), DUMP_BOOL(ptrP->isPaused), DUMP_BOOL(ptrP->isForwarding));
    fprintf(stderr, "\"BackWard\":%f, \"SlowMotion\":%d, \"Speed\":%d, \"AVSync\":%d,", ptrP->BackWard, ptrP->SlowMotion, ptrP->Speed, ptrP->AVSync);
    fputs(" \"isVideo\":false, \"isAudio\":false, \"isSubtitle\":false }}\n", stderr);
    funlockfile(stderr);
}

static int ChangeSpeed(const gboolean result, const float fSpeed)
{
    if(result)
    {
        g_playback_info.isForwarding = 0;
        g_playback_info.BackWard     = 0;
        g_playback_info.SlowMotion   = 0;
        g_playback_info.Speed        = 1;

        int iSpeed = (int)fSpeed;
        int iRSpeed = (int) (1.0 / fSpeed);
        if(1 < iRSpeed)
        {
            /* SLOWMOTION */
            g_playback_info.SlowMotion = iRSpeed;
        }
        else if(1 < iSpeed)
        {
            /* FASTFORWARD */
            g_playback_info.isForwarding = 1;
            g_playback_info.Speed        = iSpeed;
        }
        else if(0 > iSpeed)
        {
            /* FASTBACKWARD */
            g_playback_info.BackWard     = iSpeed;

        }
        else if(1 != iSpeed)
        {
            /* This should never happen */
            backend_set_speed(1.0); /* force normal speed */
        }
        InfoStructChanged();
        return 0;
    }

    return -1;
}

static void gstCBsubtitleAvail(GstElement *subsink, GstBuffer *buffer, G_GNUC_UNUSED gpointer user_data)
{
    if (!buffer)
        return;

    /* picture subtitles are taken only so they do not stop the stream */
    g_autoptr(GstPad) pad = gst_element_get_static_pad(subsink, "sink");
    g_autoptr(GstCaps) caps = pad ? gst_pad_get_current_caps(pad) : NULL;
    const GstStructure *cs = (caps && gst_caps_get_size(caps) > 0) ? gst_caps_get_structure(caps, 0) : NULL;
    int ccPayload = SubtitleCcPayload(cs);
    gboolean text = TRUE;
    if (cs && ccPayload < 0)
    {
        const gchar *name = gst_structure_get_name(cs);
        text = !g_str_has_prefix(name, "subpicture/") && !g_str_has_prefix(name, "video/");
    }
    if (!text)
    {
        /* -G: PGS / DVB / DVD as PNG files (else only taken and dropped) */
        if (GsubEnabled() && g_subtitle_idx >= 0 && CC_TRACK_ID != g_subtitle_idx)
        {
            GsubBuffer(pad, cs, buffer, g_subtitle_idx);
        }
        gst_buffer_unref(buffer);
        return;
    }

    GstMapInfo map;
    if (!gst_buffer_map(buffer, &map, GST_MAP_READ))
    {
        gst_buffer_unref(buffer);
        return;
    }

    if (ccPayload >= 0)
    {
        /* a CEA-608 stream (MOV c608): the pairs to the caption decoder,
         * with their stream time like the video's captions */
        g_autoptr(GstEvent) segEvent = pad ? gst_pad_get_sticky_event(pad, GST_EVENT_SEGMENT, 0) : NULL;
        if (segEvent && GST_BUFFER_PTS_IS_VALID(buffer))
        {
            const GstSegment *segment = NULL;
            gst_event_parse_segment(segEvent, &segment);
            guint64 st = gst_segment_to_stream_time(segment, GST_FORMAT_TIME, GST_BUFFER_PTS(buffer));
            if (GST_CLOCK_TIME_IS_VALID(st))
            {
                CcStreamBuffer(map.data, map.size, ccPayload, (gint64)GST_TIME_AS_MSECONDS(st));
            }
        }
    }
    else if (GST_BUFFER_PTS_IS_VALID(buffer) && GST_BUFFER_DURATION_IS_VALID(buffer))
    {
        /* ASS dialogue fields and WebVTT tags taken off */
        g_autofree gchar *data = SubtitleText(cs, map.data, map.size);
        if (!data || '\0' == data[0])
        {
            gst_buffer_unmap(buffer, &map);
            gst_buffer_unref(buffer);
            return;
        }
        GstMessage *message = gst_message_new_application(GST_OBJECT(g_gst_playbin),
            gst_structure_new ("subtitle",
                "start", GST_TYPE_CLOCK_TIME, GST_BUFFER_PTS(buffer),
                "duration", GST_TYPE_CLOCK_TIME, GST_BUFFER_DURATION(buffer),
                "text", G_TYPE_STRING, data, NULL)
            );
        gst_element_post_message(g_gst_playbin, message);
    }
    gst_buffer_unmap(buffer, &map);
    gst_buffer_unref(buffer);
}

static void gstCBsubsinkSync(GObject *subsink, GParamSpec *pspec, gpointer user_data)
{
    gboolean sync = FALSE;

    (void)pspec;
    (void)user_data;
    /* playsink turns sync on when it builds the text chain */
    g_object_get(subsink, "sync", &sync, NULL);
    if (sync)
        g_object_set(subsink, "sync", FALSE, NULL);
}

static void gsElementAddedCallback(G_GNUC_UNUSED GstBin *bin, GstElement *element, gpointer data)
{
    g_autofree gchar *elementname = gst_element_get_name(element);

    {
        if (g_str_has_prefix(elementname, "queue2"))
        {
            if(g_download_buffer_path && strlen(g_download_buffer_path))
            {
                g_object_set(G_OBJECT(element), "temp-template", g_download_buffer_path, NULL);
            }
            else
            {
                g_object_set(G_OBJECT(element), "temp-template", NULL, NULL);
            }
        }
        else if ((g_str_has_prefix(elementname, "uridecodebin")
            || g_str_has_prefix(elementname, "decodebin")) &&
            !g_object_get_data(G_OBJECT(element), "gst2-element-added"))
        {
            /*
             * Listen for queue2 element added to uridecodebin / decodebin as well.
             * Ignore other bins since they may have unrelated queues. Once:
             * playbin adds its uridecodebin again after every READY
             */
            g_object_set_data(G_OBJECT(element), "gst2-element-added", GINT_TO_POINTER(1));
            g_signal_connect(element, "element-added", G_CALLBACK(gsElementAddedCallback), data);
        }
    }
}

static gboolean isConfigurableHttpSrc(GstElement *element)
{
    /* souphttpsrc: the only source with a cookies property of the format we expect */
    GParamSpec* pspec = g_object_class_find_property(G_OBJECT_GET_CLASS(element), "cookies");
    return (pspec && G_TYPE_STRV == pspec->value_type) ? TRUE : FALSE;
}

/*
 * Apply the -H fields to an http source. Used for playbin's source, the
 * DASH pipeline's source and every http source adaptive demuxers
 * (hlsdemux, dashdemux) create for playlists, fragments and keys.
 */
void gstApplyHttpHeaders(GstElement *element)
{
    g_autoptr(GstStructure) extraHeaders = NULL;
    StrPair_t **headerField = NULL;

    if (!element || !isConfigurableHttpSrc(element))
    {
        return;
    }

    /* also without -H: an expired or self-signed certificate plays (as
     * servicemp3 does) */
    if (g_object_class_find_property(G_OBJECT_GET_CLASS(element), "ssl-strict") != 0)
    {
        g_object_set(G_OBJECT(element), "ssl-strict", FALSE, NULL);
    }
    if (!g_ptr_http_header_fields)
    {
        return;
    }

    /* keep what the owner already set (adaptive demuxers add Referer and
     * Cache-Control to fragment sources) and add all our headers to it;
     * setting one structure per header kept only the last one */
    if (g_object_class_find_property(G_OBJECT_GET_CLASS(element), "extra-headers") != 0)
    {
        g_object_get(element, "extra-headers", &extraHeaders, NULL);
    }
    if (!extraHeaders)
    {
        extraHeaders = gst_structure_new_empty("extra-headers");
    }

    for (headerField = g_ptr_http_header_fields; *headerField; ++headerField)
    {
        const gchar *key = (*headerField)->pKey;
        const gchar *val = (*headerField)->pVal;

        if (!strcmp(key, "proxy-id"))
        {
            g_object_set(element, "proxy-id", val, NULL);
        }
        else if (!strcmp(key, "proxy-pw"))
        {
            g_object_set(element, "proxy-pw", val, NULL);
        }
        else if (!strcmp(key, "proxy"))
        {
            g_object_set(element, "proxy", val, NULL);
        }
        else if (!g_ascii_strcasecmp(key, "User-Agent"))
        {
            g_object_set(element, "user-agent", val, NULL);
        }
        else if (!g_ascii_strcasecmp(key, "Cookie"))
        {
            /* one entry: souphttpsrc sends each entry as its own Cookie
             * value, so "a=1; b=2" must not be split (and never at ',') */
            const gchar *cookies[] = { val, NULL };
            g_object_set(element, "cookies", cookies, NULL);
        }
        else
        {
            gst_structure_set(extraHeaders, key, G_TYPE_STRING, val, NULL);
        }
    }

    if (gst_structure_n_fields(extraHeaders) > 0)
    {
        g_object_set(element, "extra-headers", extraHeaders, NULL);
    }
}

/*
 * A live stream over http (TS without a length) that the server closes:
 * exteplayer3 opens it again inside ffmpeg (reconnect_streamed); here the EOS
 * of playbin's source ended playback and the front end started the player
 * again (ServiceApp "live stream ended, reconnect": 1.5-4.7 s without a
 * picture, 105 times in 180 plays of a real-world run, exteplayer3 twice).
 * The source's EOS is held back and the source alone opens the URL again
 * (READY -> PLAYING: from byte 0, no Range a live server does not know); the
 * demuxer and the decoders play on. At most LIVE_RECONNECT_MAX times in a row
 * without LIVE_RECONNECT_DATA in between, then the EOS goes through.
 */
#define LIVE_RECONNECT_MAX 5
#define LIVE_RECONNECT_DATA ((guint64)256 * 1024)
#define LIVE_RECONNECT_MSG "gst2-live-reconnect"

static GMutex g_live_lock;
static gint g_live_armed;      /* the open stream has no length (busOnAsyncDone) */
static guint64 g_live_bytes;   /* since the last (re)connect */
static guint g_live_tries;     /* reconnects in a row without LIVE_RECONNECT_DATA */
static GstElement *g_live_src; /* the watched source (source-setup), a reference */
static void liveArm(void);

/*
 * A server whose Accept-Ranges is not "bytes" (RFC 9110: the unit it takes;
 * an Xtream catch-up nginx sends "Accept-Ranges: 0-<size>") does not seek:
 * that one answers every Range with 206 and the matching Content-Range but
 * sends the file from byte 0. A seek then fed tsdemux the start of the file
 * at the new offset: every later seek failed ("Couldn't convert start
 * position to an offset"), ~600 warnings a second, the CPU from 4 to 65 %.
 * souphttpsrc only takes "none" as not seekable - seeks are refused here.
 */
static gint g_http_no_range;      /* the open http stream does not seek */
static gint g_http_no_range_said; /* the warning went out (once a play) */
static gchar g_http_ranges[64];   /* the Accept-Ranges value, g_live_lock */

/* streaming thread: the http-headers event of the source */
static void rangeHeaderCheck(GstEvent *event)
{
    const GstStructure *s = gst_event_get_structure(event);
    g_autoptr(GstStructure) resp = NULL;
    gint i, n;
    if (!s || !gst_structure_has_name(s, "http-headers") ||
        !gst_structure_get(s, "response-headers", GST_TYPE_STRUCTURE, &resp, NULL) || !resp)
    {
        return;
    }
    n = gst_structure_n_fields(resp);
    for (i = 0; i < n; i++)
    {
        const gchar *name = gst_structure_nth_field_name(resp, i);
        const gchar *val = NULL;
        g_autofree gchar *low = NULL;
        if (g_ascii_strcasecmp(name, "Accept-Ranges"))
        {
            continue;
        }
        val = gst_structure_get_string(resp, name);
        if (!val)
        {
            return; /* several values: left alone */
        }
        low = g_ascii_strdown(val, -1);
        if (!strstr(low, "bytes"))
        {
            g_mutex_lock(&g_live_lock);
            g_strlcpy(g_http_ranges, val, sizeof(g_http_ranges));
            g_mutex_unlock(&g_live_lock);
            if (!g_atomic_int_get(&g_http_no_range))
            {
                LogDiag("http: Accept-Ranges \"%s\", the stream does not seek", val);
            }
            g_atomic_int_set(&g_http_no_range, 1);
        }
        return;
    }
}

/* main thread: a seek of a stream whose server does not seek - refused */
static gboolean rangeRefused(void)
{
    gchar val[sizeof(g_http_ranges)];
    if (g_is_local_file || !g_atomic_int_get(&g_http_no_range))
    {
        return FALSE;
    }
    if (!g_atomic_int_get(&g_http_no_range_said))
    {
        g_atomic_int_set(&g_http_no_range_said, 1);
        g_mutex_lock(&g_live_lock);
        g_strlcpy(val, g_http_ranges, sizeof(val));
        g_mutex_unlock(&g_live_lock);
        /* the value comes from the server: only plain characters in JSON */
        g_strcanon(val, "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789-,. ", '_');
        fprintf(stderr, "{\"GST_WARNING\":{\"msg\":\"the server does not seek (Accept-Ranges: %s), no seek\"}}\n", val);
    }
    return TRUE;
}

static void liveReset(void)
{
    g_atomic_int_set(&g_http_no_range, 0);
    g_atomic_int_set(&g_http_no_range_said, 0);
    g_atomic_int_set(&g_live_armed, 0);
    g_mutex_lock(&g_live_lock);
    g_live_bytes = 0;
    g_live_tries = 0;
    g_clear_object(&g_live_src);
    g_mutex_unlock(&g_live_lock);
}

/* streaming thread of playbin's http source */
static GstPadProbeReturn liveSrcProbe(GstPad *pad, GstPadProbeInfo *info, G_GNUC_UNUSED gpointer data)
{
    GstEvent *event;
    GstElement *src;
    guint tries;
    if (GST_PAD_PROBE_INFO_TYPE(info) & GST_PAD_PROBE_TYPE_BUFFER)
    {
        GstBuffer *buf = GST_PAD_PROBE_INFO_BUFFER(info);
        g_mutex_lock(&g_live_lock);
        g_live_bytes += buf ? gst_buffer_get_size(buf) : 0;
        if (g_live_bytes >= LIVE_RECONNECT_DATA)
        {
            g_live_tries = 0;
        }
        g_mutex_unlock(&g_live_lock);
        return GST_PAD_PROBE_OK;
    }
    event = GST_PAD_PROBE_INFO_EVENT(info);
    if (event && GST_EVENT_TYPE(event) == GST_EVENT_CUSTOM_DOWNSTREAM_STICKY)
    {
        rangeHeaderCheck(event);
        return GST_PAD_PROBE_OK;
    }
    if (!event || GST_EVENT_TYPE(event) != GST_EVENT_EOS || !g_atomic_int_get(&g_live_armed))
    {
        return GST_PAD_PROBE_OK;
    }
    g_mutex_lock(&g_live_lock);
    tries = g_live_tries;
    if (tries < LIVE_RECONNECT_MAX)
    {
        g_live_tries = ++tries;
        g_live_bytes = 0;
    }
    else
    {
        /* used up: the error of this EOS is fatal (liveSrcError) */
        g_live_tries = LIVE_RECONNECT_MAX + 1;
        tries = 0;
    }
    g_mutex_unlock(&g_live_lock);
    if (0 == tries)
    {
        LogDiag("live: the server closed the stream again without data, the end goes through");
        return GST_PAD_PROBE_OK;
    }
    /* the main thread opens it again: a state change is no business of the
     * streaming thread */
    src = gst_pad_get_parent_element(pad);
    if (!src)
    {
        return GST_PAD_PROBE_OK;
    }
    gst_element_post_message(src, gst_message_new_application(GST_OBJECT(src),
                             gst_structure_new(LIVE_RECONNECT_MSG, "try", G_TYPE_UINT, tries, NULL)));
    gst_object_unref(src);
    return GST_PAD_PROBE_DROP;
}

/* main thread: an error of the watched live source with reconnects left */
static gboolean liveSrcError(GstMessage *msg)
{
    gboolean own;
    if (!g_atomic_int_get(&g_live_armed))
    {
        return FALSE;
    }
    g_mutex_lock(&g_live_lock);
    /* <=: the streaming thread may have counted this error's reconnect
     * already (the last one is LIVE_RECONNECT_MAX); used up is MAX + 1 */
    own = g_live_src && GST_MESSAGE_SRC(msg) == GST_OBJECT(g_live_src) && g_live_tries <= LIVE_RECONNECT_MAX;
    g_mutex_unlock(&g_live_lock);
    return own;
}

/* main thread: an error of the watched live source after its reconnects
 * are used up - the end of playback, no restart of the pipeline */
static gboolean liveSrcUsedUp(GstMessage *msg)
{
    gboolean own;
    if (!g_atomic_int_get(&g_live_armed))
    {
        return FALSE;
    }
    g_mutex_lock(&g_live_lock);
    own = g_live_src && GST_MESSAGE_SRC(msg) == GST_OBJECT(g_live_src) && g_live_tries > LIVE_RECONNECT_MAX;
    g_mutex_unlock(&g_live_lock);
    return own;
}

/* main thread, every poll: a stream that plays before its preroll message
 * (the live start with the first picture) is armed as well */
static void liveArmTick(void)
{
    gboolean watched;
    if (g_atomic_int_get(&g_live_armed) || !g_playback_info.isPlaying || g_playback_info.isPaused)
    {
        return;
    }
    g_mutex_lock(&g_live_lock);
    watched = g_live_src && g_live_bytes > 0;
    g_mutex_unlock(&g_live_lock);
    if (watched)
    {
        liveArm();
    }
}

/* main thread: the source of the message opens the stream again */
static void liveSrcReconnect(GstMessage *msg)
{
    GstElement *src = GST_ELEMENT(GST_MESSAGE_SRC(msg));
    guint tries = 0;
    gst_structure_get_uint(gst_message_get_structure(msg), "try", &tries);
    fprintf(stderr, "{\"GST_WARNING\":{\"msg\":\"live stream closed by the server, reconnect %u of %d\",\"reconnect\":%u}}\n",
            tries, LIVE_RECONNECT_MAX, tries);
    gst_element_set_state(src, GST_STATE_READY);
    if (!gst_element_sync_state_with_parent(src))
    {
        LogDiag("live: the source did not start again");
    }
}

/* main thread, the stream prerolled: a live stream - no length in time and
 * none in bytes (a file the server gives a Content-Length ends for real, it
 * would start again from the beginning) */
static void liveArm(void)
{
    g_autoptr(GstElement) src = NULL;
    gint64 bytes = -1;
    gboolean live = FALSE;
    g_mutex_lock(&g_live_lock);
    src = g_live_src ? gst_object_ref(g_live_src) : NULL;
    g_mutex_unlock(&g_live_lock);
    if (src && g_gst_playbin && !g_is_local_file && !isDashPipeline() && noLength())
    {
        live = !(gst_element_query_duration(src, GST_FORMAT_BYTES, &bytes) && bytes > 0);
    }
    if (live != (gboolean)g_atomic_int_get(&g_live_armed))
    {
        LogDiag("live: %s", live ? "a closed stream is opened again" : "no reconnect (a length)");
    }
    g_atomic_int_set(&g_live_armed, live ? 1 : 0);
}

/* source-setup of playbin / playbin3 (playbin3 has no "source" property):
 * playbin's own http source of a stream that is no playlist / manifest
 * (their sources inside hlsdemux / dashdemux end on their own) */
static void liveSrcSetup(G_GNUC_UNUSED GstElement *playbin, GstElement *element, G_GNUC_UNUSED gpointer data)
{
    g_autofree gchar *path = NULL;
    g_autoptr(GstPad) pad = NULL;
    if (!element || !g_filename || g_is_local_file || !isConfigurableHttpSrc(element))
    {
        return;
    }
    path = g_ascii_strdown(g_filename, (gssize)strcspn(g_filename, "?#"));
    if (g_str_has_suffix(path, ".m3u8") || g_str_has_suffix(path, ".mpd"))
    {
        return;
    }
    pad = gst_element_get_static_pad(element, "src");
    if (!pad)
    {
        return;
    }
    gst_pad_add_probe(pad, (GstPadProbeType)(GST_PAD_PROBE_TYPE_BUFFER | GST_PAD_PROBE_TYPE_EVENT_DOWNSTREAM),
                      liveSrcProbe, NULL, NULL);
    g_mutex_lock(&g_live_lock);
    g_clear_object(&g_live_src);
    g_live_src = gst_object_ref(element);
    g_mutex_unlock(&g_live_lock);
}

static void gstSourceChangedCallback(G_GNUC_UNUSED GObject *object, G_GNUC_UNUSED GParamSpec *pspec,
                                     G_GNUC_UNUSED gpointer data)
{
    g_autoptr(GstElement) element = NULL;

    g_object_get(g_gst_playbin, "source", &element, NULL);
    if (element)
    {
        gstApplyHttpHeaders(element);
        if (isConfigurableHttpSrc(element))
        {
            /* the stream source: souphttpsrc gives up after 15 s and 3
             * retries, a slow server or a short drop ended playback (the
             * values of servicemp3 and of the DASH pipeline) */
            g_object_set(G_OBJECT(element), "timeout", HTTP_TIMEOUT_S, "retries", HTTP_RETRIES, NULL);
        }
    }
}

/*
 * The real bitrate of the played video / audio (streams rarely tag it):
 * bytes over the PTS span at the hardware sinks' pads. Not bytes per wall
 * clock second - the sinks read files far ahead (OpenViX counts per second).
 */
typedef struct
{
    guint64 bytes;
    GstClockTime first;
    GstClockTime last;
} BrCount_t;

static GMutex g_br_lock;
static BrCount_t g_br[2];                 /* 0 video, 1 audio */
static gulong g_br_probe[2];
static GstPad *g_br_pad[2];
static int g_br_last[2] = { -1, -1 };

static GstPadProbeReturn brProbe(G_GNUC_UNUSED GstPad *pad, GstPadProbeInfo *info, gpointer data)
{
    BrCount_t *c = &g_br[GPOINTER_TO_INT(data)];
    GstBuffer *buf = GST_PAD_PROBE_INFO_BUFFER(info);
    GstClockTime pts = buf ? GST_BUFFER_PTS(buf) : GST_CLOCK_TIME_NONE;
    if (!buf)
    {
        return GST_PAD_PROBE_OK;
    }
    g_mutex_lock(&g_br_lock);
    c->bytes += gst_buffer_get_size(buf);
    if (GST_CLOCK_TIME_IS_VALID(pts))
    {
        if (!GST_CLOCK_TIME_IS_VALID(c->first) || pts < c->first)
        {
            c->first = pts;
        }
        if (!GST_CLOCK_TIME_IS_VALID(c->last) || pts > c->last)
        {
            c->last = pts;
        }
    }
    g_mutex_unlock(&g_br_lock);
    return GST_PAD_PROBE_OK;
}

/* main thread: the probe of slot i (0 video, 1 audio) off, its count reset */
static void brDetachSlot(int i)
{
    if (g_br_pad[i])
    {
        gst_pad_remove_probe(g_br_pad[i], g_br_probe[i]);
        gst_clear_object(&g_br_pad[i]);
    }
    g_br_last[i] = -1;
    g_mutex_lock(&g_br_lock);
    g_br[i].bytes = 0;
    g_br[i].first = g_br[i].last = GST_CLOCK_TIME_NONE;
    g_mutex_unlock(&g_br_lock);
}

static void brDetach(void)
{
    brDetachSlot(0);
    brDetachSlot(1);
}

static void brAttachSlot(int i, GstElement *sink)
{
    if (sink && (g_br_pad[i] = gst_element_get_static_pad(sink, "sink")))
    {
        g_br_probe[i] = gst_pad_add_probe(g_br_pad[i], GST_PAD_PROBE_TYPE_BUFFER, brProbe, GINT_TO_POINTER(i), NULL);
    }
}

static void brAttach(GstElement *vsink, GstElement *asink)
{
    brDetach();
    brAttachSlot(0, vsink);
    brAttachSlot(1, asink);
}

/* main thread: after a DASH audio switch the probe goes on the new audio
 * sink once dashParsedPadAdded made it (a streaming thread: g_br_pad is
 * the main thread's) */
static void brDashAudioTick(void)
{
    GstElement *asink = NULL;
    if (!g_ps.br_audio_wait || !isDashPipeline())
    {
        return;
    }
    g_mutex_lock(&g_dash_lock);
    if (g_dash.asink)
    {
        asink = GST_ELEMENT(gst_object_ref(g_dash.asink));
    }
    g_mutex_unlock(&g_dash_lock);
    if (!asink)
    {
        return;
    }
    g_ps.br_audio_wait = FALSE;
    brDetachSlot(1);
    brAttachSlot(1, asink);
    if (g_ps.br_audio_cached && !g_dvbAudioSink && !strcmp(g_type_name(G_OBJECT_TYPE(asink)), "GstDVBAudioSink"))
    {
        /* the old one was the cached dvb audio sink: the new one is */
        g_dvbAudioSink = GST_ELEMENT(gst_object_ref(asink));
    }
    g_ps.br_audio_cached = FALSE;
    gst_object_unref(asink);
}

/* main loop: every 5 s of playing, BITRATE when a value changed by 5 % */
static void brTick(void)
{
    gint64 now = g_get_monotonic_time() / 1000;
    int kbps[2] = { -1, -1 };
    int i;
    brDashAudioTick();
    if ((!g_br_pad[0] && !g_br_pad[1]) || now - g_ps.br_reported_at < 5000)
    {
        return;
    }
    g_ps.br_reported_at = now;
    g_mutex_lock(&g_br_lock);
    for (i = 0; i < 2; ++i)
    {
        BrCount_t *c = &g_br[i];
        if (GST_CLOCK_TIME_IS_VALID(c->first) && c->last > c->first + GST_SECOND)
        {
            kbps[i] = (int)(c->bytes * 8 * GST_MSECOND / (c->last - c->first));
        }
        /* the next window */
        c->bytes = 0;
        c->first = c->last = GST_CLOCK_TIME_NONE;
    }
    g_mutex_unlock(&g_br_lock);
    if ((kbps[0] >= 0 && abs(kbps[0] - g_br_last[0]) * 20 > g_br_last[0]) ||
        (kbps[1] >= 0 && abs(kbps[1] - g_br_last[1]) * 20 > g_br_last[1]))
    {
        fprintf(stderr, "{\"BITRATE\":{\"v\":%d,\"a\":%d}}\n", kbps[0], kbps[1]);
        g_br_last[0] = kbps[0];
        g_br_last[1] = kbps[1];
    }
}

static void gstSetupIFDSrc(GstElement *element)
{
    if (NULL != g_gstIFDSrc || strcmp(g_type_name(G_OBJECT_TYPE(element)), "GstIFDSrc"))
    {
        return;
    }
    g_gstIFDSrc = GST_ELEMENT_CAST(gst_object_ref(element));
    g_object_set(G_OBJECT(g_gstIFDSrc), "timeout", g_iptv_download_timeout, NULL);
    g_object_set(G_OBJECT(g_gstIFDSrc), "is_live", g_is_live, NULL);
}

/*
 * SCTE-35 / emsg ad markers (FAST channels, US live streams): the player
 * never acts on them, so they are dropped at the demuxers before an element
 * downstream mishandles them (as OpenBh does).
 */
static gboolean isAdMarker(const GstStructure *s)
{
    const gchar *n = s ? gst_structure_get_name(s) : NULL;
    return n && (strcasestr(n, "scte") || strcasestr(n, "emsg") || strcasestr(n, "splice") ||
                 strcasestr(n, "mpegts-section") || strcasestr(n, "cue-out") || strcasestr(n, "cue-in") ||
                 strcasestr(n, "daterange"));
}

static GstPadProbeReturn adMarkerProbe(G_GNUC_UNUSED GstPad *pad, GstPadProbeInfo *info, G_GNUC_UNUSED gpointer data)
{
    GstEvent *ev = GST_PAD_PROBE_INFO_EVENT(info);
    if (ev && (GST_EVENT_TYPE(ev) == GST_EVENT_CUSTOM_DOWNSTREAM || GST_EVENT_TYPE(ev) == GST_EVENT_CUSTOM_DOWNSTREAM_STICKY ||
               GST_EVENT_TYPE(ev) == GST_EVENT_CUSTOM_DOWNSTREAM_OOB || GST_EVENT_TYPE(ev) == GST_EVENT_CUSTOM_BOTH ||
               GST_EVENT_TYPE(ev) == GST_EVENT_CUSTOM_BOTH_OOB) &&
        isAdMarker(gst_event_get_structure(ev)))
    {
        return GST_PAD_PROBE_DROP;
    }
    return GST_PAD_PROBE_OK;
}

static void adMarkerPadAdded(G_GNUC_UNUSED GstElement *element, GstPad *pad, G_GNUC_UNUSED gpointer data)
{
    if (GST_PAD_IS_SRC(pad))
    {
        gst_pad_add_probe(pad, GST_PAD_PROBE_TYPE_EVENT_DOWNSTREAM, adMarkerProbe, NULL, NULL);
    }
}

static void stripAdMarkers(GstElement *element)
{
    static const char *const demuxers[] = { "dashdemux", "dashdemux2", "hlsdemux", "hlsdemux2", "tsdemux", "qtdemux", NULL };
    GstElementFactory *factory = gst_element_get_factory(element);
    const gchar *name = factory ? gst_plugin_feature_get_name(GST_PLUGIN_FEATURE(factory)) : NULL;
    g_autoptr(GstIterator) it = NULL;
    GValue v = G_VALUE_INIT;
    gboolean done = FALSE;
    int i;
    for (i = 0; name && demuxers[i] && strcmp(name, demuxers[i]); ++i)
    {
    }
    if (!name || !demuxers[i])
    {
        return;
    }
    if (g_object_class_find_property(G_OBJECT_GET_CLASS(element), "send-scte35-events"))
    {
        g_object_set(G_OBJECT(element), "send-scte35-events", FALSE, NULL);
    }
    it = gst_element_iterate_src_pads(element);
    while (!done)
    {
        switch (gst_iterator_next(it, &v))
        {
        case GST_ITERATOR_OK:
            adMarkerPadAdded(element, GST_PAD(g_value_get_object(&v)), NULL);
            g_value_reset(&v);
            break;
        case GST_ITERATOR_RESYNC:
            gst_iterator_resync(it);
            break;
        default:
            done = TRUE;
            break;
        }
    }
    g_value_unset(&v);
    g_signal_connect(element, "pad-added", G_CALLBACK(adMarkerPadAdded), NULL);
}

/*
 * The multiqueue of decodebin: at most MQ_MAX_BYTES. decodebin sets no byte
 * limit for adaptive streams, and the unsynced subtitle sink empties the text
 * queue at once - multiqueue takes that for a starving queue and raised the
 * limits of the others again and again: an https HLS with WebVTT grew to
 * 187 MB and 106 % CPU, a Dolby Vision 4K60 HLS to 166 MB (box; capped: 66 /
 * 64 MB, no case worse). decodebin sets the limits again on the way: each
 * change is capped once more. A smaller limit it sets stays.
 */
#define MQ_MAX_BYTES ((guint)(8 * 1024 * 1024))

static void mqCapBytes(GObject *mq, G_GNUC_UNUSED GParamSpec *pspec, G_GNUC_UNUSED gpointer data)
{
    guint bytes = 0;
    g_object_get(mq, "max-size-bytes", &bytes, NULL);
    if (0 == bytes || bytes > MQ_MAX_BYTES)
    {
        g_object_set(mq, "max-size-bytes", MQ_MAX_BYTES, NULL);
    }
}

static GstPadProbeReturn tsEosProbe(G_GNUC_UNUSED GstPad *pad, GstPadProbeInfo *info, G_GNUC_UNUSED gpointer data)
{
    GstEvent *event = GST_PAD_PROBE_INFO_EVENT(info);
    if (event && GST_EVENT_TYPE(event) == GST_EVENT_EOS)
    {
        g_atomic_int_set(&g_ts_demux_eos, 1);
    }
    else if (event && GST_EVENT_TYPE(event) == GST_EVENT_FLUSH_STOP)
    {
        g_atomic_int_set(&g_ts_demux_eos, 0);
    }
    return GST_PAD_PROBE_OK;
}

static void tsPadAdded(G_GNUC_UNUSED GstElement *element, GstPad *pad, G_GNUC_UNUSED gpointer data)
{
    if (GST_PAD_IS_SRC(pad))
    {
        gst_pad_add_probe(pad, (GstPadProbeType)(GST_PAD_PROBE_TYPE_EVENT_DOWNSTREAM | GST_PAD_PROBE_TYPE_EVENT_FLUSH),
                          tsEosProbe, NULL, NULL);
    }
}

/* playbin: the EOS of tsdemux (g_ts_demux_eos) */
static void tsEosHook(G_GNUC_UNUSED GstBin *bin, G_GNUC_UNUSED GstBin *subBin, GstElement *element,
                      G_GNUC_UNUSED gpointer data)
{
    GstElementFactory *factory = gst_element_get_factory(element);
    if (factory && !strcmp(gst_plugin_feature_get_name(GST_PLUGIN_FEATURE(factory)), "tsdemux"))
    {
        g_signal_connect(element, "pad-added", G_CALLBACK(tsPadAdded), NULL);
    }
}

static void mqCapHook(G_GNUC_UNUSED GstBin *bin, G_GNUC_UNUSED GstBin *subBin, GstElement *element,
                      G_GNUC_UNUSED gpointer data)
{
    GstElementFactory *factory = gst_element_get_factory(element);
    if (factory && !strcmp(gst_plugin_feature_get_name(GST_PLUGIN_FEATURE(factory)), "multiqueue"))
    {
        g_signal_connect(element, "notify::max-size-bytes", G_CALLBACK(mqCapBytes), NULL);
        mqCapBytes(G_OBJECT(element), NULL, NULL);
    }
}

static void gstDeepElementAddedCallback(G_GNUC_UNUSED GstBin *bin, G_GNUC_UNUSED GstBin *subBin, GstElement *element,
                                        G_GNUC_UNUSED gpointer data)
{
    stripAdMarkers(element);
    gstApplyHttpHeaders(element);
    if (g_iptv_download_timeout > 0)
    {
        gstSetupIFDSrc(element);
    }
}

static GstBusSyncReply gstBusSyncHandler(G_GNUC_UNUSED GstBus *bus, GstMessage *message,
                                         G_GNUC_UNUSED gpointer user_data)
{
    /* streaming threads: backend_deinit may take the pipe away */
    int sfd = g_atomic_int_get(&g_sfd);
    if (GST_MESSAGE_EOS == GST_MESSAGE_TYPE(message))
    {
        /* the seek generation it was posted in (gstBusCall), + 1: 0 none */
        gst_mini_object_set_qdata(GST_MINI_OBJECT_CAST(message), g_eos_gen_quark,
                                  GINT_TO_POINTER(g_atomic_int_get(&g_seek_gen) + 1), NULL);
    }
    if(0 < sfd)
    {
        int savedErrno = errno; /* In case we change 'errno' */
        if (write(sfd, "x", 1) < 0)   /* wake up main loop */
        {
            /* the pipe is full: the main loop is awake anyway */
        }
        errno = savedErrno;
    }

    return GST_BUS_PASS;
}

/* one chapter entry of the TOC (and its sub-entries: an edition holds the
 * chapters) into the c_l line, times in ms like exteplayer3 */
static void ChaptersAdd(GString *out, GstTocEntry *entry, int *id)
{
    GList *sub = gst_toc_entry_get_sub_entries(entry);
    if (GST_TOC_ENTRY_TYPE_CHAPTER == gst_toc_entry_get_entry_type(entry))
    {
        gint64 start = -1;
        gint64 stop = -1;
        g_autofree gchar *title = NULL;
        GstTagList *tags = gst_toc_entry_get_tags(entry);
        gst_toc_entry_get_start_stop_times(entry, &start, &stop);
        if (tags)
        {
            gst_tag_list_get_string(tags, GST_TAG_TITLE, &title);
        }
        if (start >= 0)
        {
            g_autofree gchar *escaped = json_escape(title ? title : "");
            g_string_append_printf(out, "%s{\"id\":%d,\"s\":%lld,\"e\":%lld,\"t\":\"%s\"}", *id ? "," : "", *id,
                                   (long long)(start / GST_MSECOND), (long long)(stop >= 0 ? stop / GST_MSECOND : -1), escaped);
            ++*id;
        }
    }
    for (; sub; sub = sub->next)
    {
        ChaptersAdd(out, (GstTocEntry *)sub->data, id);
    }
}

static void ChaptersFromToc(GstToc *toc)
{
    GString *out = g_string_new("{\"c_l\":[");
    GList *e = NULL;
    int id = 0;
    for (e = gst_toc_get_entries(toc); e; e = e->next)
    {
        ChaptersAdd(out, (GstTocEntry *)e->data, &id);
    }
    g_string_append(out, "]}");
    if (g_strcmp0(out->str, g_chapters_line))
    {
        g_free(g_chapters_line);
        g_chapters_line = g_string_free(out, FALSE);
        fprintf(stderr, "%s\n", g_chapters_line);
    }
    else
    {
        g_string_free(out, TRUE);
    }
}

/* big endian, byte by byte (box fields are not aligned) */
static guint64 Be32(const guint8 *p)
{
    return ((guint64)p[0] << 24) | ((guint64)p[1] << 16) | ((guint64)p[2] << 8) | p[3];
}

static guint64 Be64(const guint8 *p)
{
    return (Be32(p) << 32) | Be32(p + 4);
}

/* the payload of the first box "type" in buf[0..size) (no search inside) */
static const guint8 *Mp4Box(const guint8 *buf, gsize size, const char *type, gsize *len)
{
    gsize pos = 0;
    while (pos + 8 <= size)
    {
        guint64 bsz = Be32(buf + pos);
        gsize hdr = 8;
        if (1 == bsz && pos + 16 <= size)
        {
            bsz = Be64(buf + pos + 8);
            hdr = 16;
        }
        else if (0 == bsz)
        {
            bsz = size - pos;
        }
        if (bsz < hdr || bsz > size - pos)
        {
            return NULL;
        }
        if (!memcmp(buf + pos + 4, type, 4))
        {
            *len = (gsize)bsz - hdr;
            return buf + pos + hdr;
        }
        pos += (gsize)bsz;
    }
    return NULL;
}

/*
 * MP4 / MOV chapters in a Nero "chpl" box (moov/udta, as FFmpeg writes them):
 * qtdemux gives no TOC for them. Only a local file, only when no TOC came;
 * the moov is read (at most 32 MB) wherever it is in the file.
 */
static void ChaptersFromMp4File(void)
{
    g_autofree gchar *path = NULL;
    g_autofree guint8 *moov = NULL;
    const guint8 *udta, *chpl;
    gsize moovLen = 0, udtaLen = 0, chplLen = 0, pos;
    GString *out;
    FILE *f;
    int n, i, version;
    guint64 off = 0;
    gint64 starts[256];
    gchar *titles[256];

    if (g_chapters_line || !g_is_local_file || !g_filename)
    {
        return;
    }
    path = g_str_has_prefix(g_filename, "file://") ? g_filename_from_uri(g_filename, NULL, NULL) : g_strdup(g_filename);
    if (!path || !(g_str_has_suffix(path, ".mp4") || g_str_has_suffix(path, ".m4v") || g_str_has_suffix(path, ".m4a") ||
                   g_str_has_suffix(path, ".mov") || g_str_has_suffix(path, ".MP4") || g_str_has_suffix(path, ".MOV")))
    {
        return;
    }
    f = fopen(path, "rb");
    if (!f)
    {
        return;
    }
    for (;;)
    {
        guint8 h[16];
        guint64 bsz;
        gsize hdr = 8;
        if (fseeko(f, (off_t)off, SEEK_SET) || 8 != fread(h, 1, 8, f))
        {
            break;
        }
        bsz = Be32(h);
        if (1 == bsz)
        {
            if (8 != fread(h + 8, 1, 8, f))
            {
                break;
            }
            bsz = Be64(h + 8);
            hdr = 16;
        }
        if (bsz < hdr)
        {
            break;
        }
        if (!memcmp(h + 4, "moov", 4))
        {
            if (bsz - hdr > 32 * 1024 * 1024)
            {
                break;
            }
            moovLen = (gsize)(bsz - hdr);
            moov = g_malloc(moovLen);
            if (moovLen != fread(moov, 1, moovLen, f))
            {
                moovLen = 0;
            }
            break;
        }
        off += bsz;
    }
    fclose(f);
    udta = moovLen ? Mp4Box(moov, moovLen, "udta", &udtaLen) : NULL;
    chpl = udta ? Mp4Box(udta, udtaLen, "chpl", &chplLen) : NULL;
    if (!chpl || chplLen < 5)
    {
        return;
    }
    /* version, flags (3), with version 1 four more bytes, the count (1),
     * then per chapter: start (u64, 100 ns), title length (1), title */
    version = chpl[0];
    pos = version ? 8 : 4;
    if (pos >= chplLen)
    {
        return;
    }
    n = chpl[pos++];
    for (i = 0; i < n && i < 256; ++i)
    {
        guint len;
        if (pos + 9 > chplLen)
        {
            break;
        }
        starts[i] = (gint64)(Be64(chpl + pos) / 10000);
        len = chpl[pos + 8];
        pos += 9;
        if (pos + len > chplLen)
        {
            break;
        }
        titles[i] = g_strndup((const gchar *)chpl + pos, len);
        pos += len;
    }
    n = i;
    if (n <= 0)
    {
        return;
    }
    if (g_duration <= 0 && g_gst_playbin)
    {
        gint64 d = 0;
        if (gst_element_query_duration(g_gst_playbin, GST_FORMAT_TIME, &d) && d > 0)
        {
            g_duration = d;
        }
    }
    out = g_string_new("{\"c_l\":[");
    for (i = 0; i < n; ++i)
    {
        gint64 end = (i + 1 < n) ? starts[i + 1] : (g_duration > 0 ? (gint64)(g_duration / GST_MSECOND) : -1);
        /* UTF-8 as FFmpeg writes it, else taken as Latin-1 */
        g_autofree gchar *conv = g_utf8_validate(titles[i], -1, NULL) ? NULL :
                                 g_convert(titles[i], -1, "UTF-8", "ISO-8859-1", NULL, NULL, NULL);
        g_autofree gchar *escaped = json_escape(conv ? conv : (g_utf8_validate(titles[i], -1, NULL) ? titles[i] : ""));
        g_string_append_printf(out, "%s{\"id\":%d,\"s\":%lld,\"e\":%lld,\"t\":\"%s\"}", i ? "," : "", i,
                               (long long)starts[i], (long long)end, escaped);
        g_free(titles[i]);
    }
    g_string_append(out, "]}");
    g_chapters_line = g_string_free(out, FALSE);
    fprintf(stderr, "%s\n", g_chapters_line);
}

void backend_send_chapters(void)
{
    fprintf(stderr, "%s\n", g_chapters_line ? g_chapters_line : "{\"c_l\":[]}");
}

/* m_t like exteplayer3: only for streams without video (a radio), once the
 * tracks are known, and only when it changed. An ICY StreamTitle comes as
 * one title "Artist - Title". */
static void RadioTitleSend(void)
{
    const gchar *sep = NULL;
    g_autofree gchar *rt = NULL;
    g_autofree gchar *t = NULL;
    g_autofree gchar *a = NULL;
    g_autofree gchar *line = NULL;

    if (!g_playback_info.isReady || g_video_num > 0 || (!g_radio_title && !g_radio_artist))
    {
        return;
    }
    if (g_radio_artist && g_radio_title)
    {
        rt = g_strdup_printf("%s - %s", g_radio_artist, g_radio_title);
        t = g_strdup(g_radio_title);
        a = g_strdup(g_radio_artist);
    }
    else if (g_radio_title && NULL != (sep = strstr(g_radio_title, " - ")))
    {
        rt = g_strdup(g_radio_title);
        a = g_strndup(g_radio_title, sep - g_radio_title);
        t = g_strdup(sep + 3);
    }
    else
    {
        rt = g_strdup(g_radio_title ? g_radio_title : g_radio_artist);
        t = g_strdup(g_radio_title ? g_radio_title : "");
        a = g_strdup(g_radio_artist ? g_radio_artist : "");
    }
    {
        g_autofree gchar *ert = json_escape(rt);
        g_autofree gchar *et = json_escape(t);
        g_autofree gchar *ea = json_escape(a);
        line = g_strdup_printf("{\"m_t\":{\"rt\":\"%s\",\"t\":\"%s\",\"a\":\"%s\"}}", ert, et, ea);
    }
    if (g_strcmp0(line, g_radio_line))
    {
        fprintf(stderr, "%s\n", line);
        g_free(g_radio_line);
        g_radio_line = g_steal_pointer(&line);
    }
}

static void RadioTagsTake(GstTagList *tags)
{
    g_autofree gchar *title = NULL;
    g_autofree gchar *artist = NULL;
    gboolean changed = FALSE;
    if (gst_tag_list_get_string(tags, GST_TAG_TITLE, &title) && title && *title)
    {
        g_free(g_radio_title);
        g_radio_title = g_steal_pointer(&title);
        changed = TRUE;
    }
    if (gst_tag_list_get_string(tags, GST_TAG_ARTIST, &artist) && artist && *artist)
    {
        g_free(g_radio_artist);
        g_radio_artist = g_steal_pointer(&artist);
        changed = TRUE;
    }
    if (changed)
    {
        RadioTitleSend();
    }
}

static void RadioReset(void)
{
    g_clear_pointer(&g_radio_title, g_free);
    g_clear_pointer(&g_radio_artist, g_free);
    g_clear_pointer(&g_radio_line, g_free);
    g_clear_pointer(&g_chapters_line, g_free);
}

/* the TS seek through READY prerolled: the audio stream chosen before (only
 * once it plays: busOnAsyncDone), then the seek to the newest target */
static void reseekFinish(void)
{
    double sec = g_ts_reseek_sec;
    g_ts_reseek_sec = -1.0;
    g_ps.reseek_wait_play = FALSE;
    if (g_ts_reseek_audio >= 0)
    {
        /* as TracksApplyDeferred: the switch, the flush seek after it */
        SelectAudioStream(g_ts_reseek_audio);
        g_ts_reseek_audio = -1;
    }
    g_ps.seek_busy = FALSE;
    g_reseeking = TRUE;
    doSeek((gint64)(sec * GST_SECOND), g_ts_reseek_after, FALSE);
    g_reseeking = FALSE;
}

/* reseekFinish in PAUSED: the audio switch (its selector commit deadlocks
 * there) as a deferred track switch on the next PLAYING */
static void reseekFinishPaused(void)
{
    if (g_ts_reseek_audio >= 0)
    {
        TracksDeferAudio(g_ts_reseek_audio);
        g_ts_reseek_audio = -1;
    }
    reseekFinish();
}

/* a state change of the pipeline: the play state, the sinks */
static void busOnStateChanged(GstMessage *msg)
{
    /* We are only interested in state-changed messages from the pipeline */
    if (GST_MESSAGE_SRC(msg) == GST_OBJECT(g_gst_playbin))
    {
        GstState old_state, new_state, pending_state;
        gst_message_parse_state_changed (msg, &old_state, &new_state, &pending_state);

        if(old_state != new_state)
        {
            switch(new_state)
            {
                case GST_STATE_PAUSED:
                {
                    g_playback_info.isPaused = 1;
                    backend_query_duration(NULL);
                    break;
                }
                case GST_STATE_PLAYING:
                {
                    if (0 == g_ps.first_play_at)
                    {
                        g_ps.first_play_at = getTimestamp();
                    }
                    backend_query_duration(NULL);
                    g_playback_info.isPaused = 0;
                    bufferingSettle();
                    if (g_ps.reseek_wait_play)
                    {
                        reseekFinish();
                    }
                    TracksApplyDeferred();
                    break;
                }
                case GST_STATE_NULL:
                case GST_STATE_READY:
                default:
                    break;
            }


            GstStateChange transition = (GstStateChange)GST_STATE_TRANSITION(old_state, new_state);

            switch(transition)
            {
                case GST_STATE_CHANGE_NULL_TO_READY:
                {
                    if (g_iptv_download_timeout > 0 && NULL == g_gstIFDSrc)
                    {
                        GValue result = { 0, };
                        GstIterator *children = gst_bin_iterate_recurse(GST_BIN(g_gst_playbin));
                        if (gst_iterator_find_custom(children, match_sinktype, &result, (gpointer)"GstIFDSrc"))
                        {
                            g_gstIFDSrc = GST_ELEMENT_CAST(g_value_dup_object(&result));
                            g_value_unset(&result);
                            g_object_set(G_OBJECT(g_gstIFDSrc), "timeout", g_iptv_download_timeout, NULL);
                            g_object_set(G_OBJECT(g_gstIFDSrc), "is_live", g_is_live, NULL);
                        }
                        gst_iterator_free(children);
                    }

                    if (pending_state != GST_STATE_PLAYING)
                        gst_element_set_state(g_gst_playbin, GST_STATE_PAUSED);
                    g_playback_info.isReady = 0;
                }
                break;
                case GST_STATE_CHANGE_READY_TO_PAUSED:
                {
                    GValue result = { 0, };

                    GstIterator *children = NULL;
                    dvbSinksForget();
                    children =gst_bin_iterate_recurse(GST_BIN(g_gst_playbin));
                    if (gst_iterator_find_custom(children, match_sinktype, &result, (gpointer)"GstDVBAudioSink"))
                    {
                        g_dvbAudioSink = GST_ELEMENT_CAST(g_value_dup_object(&result));
                        g_value_unset(&result);
                    }
                    gst_iterator_free(children);
                    children = gst_bin_iterate_recurse(GST_BIN(g_gst_playbin));
                    if (gst_iterator_find_custom(children, match_sinktype, &result, (gpointer)"GstDVBVideoSink"))
                    {
                        g_dvbVideoSink = GST_ELEMENT_CAST(g_value_dup_object(&result));
                        g_value_unset(&result);
                    }
                    gst_iterator_free(children);
                    /* closed captions ride on the video buffers */
                    CcAttach(g_dvbVideoSink);
                    brAttach(g_dvbVideoSink, g_dvbAudioSink);
                }    break;
                case GST_STATE_CHANGE_PAUSED_TO_READY:
                {
                    CcDetach();
                    brDetach();
                    dvbSinksForget();
                }    break;
                case GST_STATE_CHANGE_READY_TO_NULL:
                {
                    g_playback_info.isPlaying = 0;
                }   break;
                default:
                    break;
            }
            InfoStructChanged();
        }
    }
}

/* an error: report it, restart the stream or end playback */
static void busOnError(GstMessage *msg)
{
    g_autofree gchar *debug = NULL;
    g_autoptr(GError) err = NULL;
    const GstStructure *details = NULL;
    guint http = 0;
    const gchar *domain = "other";
    g_autofree gchar *src = GST_MESSAGE_SRC(msg) ? gst_object_get_name(GST_MESSAGE_SRC(msg)) : NULL;
    gboolean fatal = TRUE;
    gboolean restartSet = FALSE; /* this error set the restart */

    gst_message_parse_error(msg, &err, &debug);
    /* the errors after a fatal one (internal data stream error, typefind
     * without data) are the same failure: warnings only - ServiceApp took
     * the last GST_ERROR, a 403 then ended as -1 and was reconnected */
    if (g_fatal_sent)
    {
        g_autofree gchar *afterMsg = json_escape(err->message);
        g_autofree gchar *afterSrc = json_escape(src ? src : "");
        fprintf(stderr, "{\"GST_WARNING\":{\"msg\":\"after the error: %s\",\"src\":\"%s\"}}\n", afterMsg, afterSrc);
        return;
    }
    /* souphttpsrc puts the HTTP status into the details */
    gst_message_parse_error_details(msg, &details);
    if (details)
    {
        gst_structure_get_uint(details, "http-status-code", &http);
    }
    if (err->domain == GST_RESOURCE_ERROR)
    {
        domain = "resource";
    }
    else if (err->domain == GST_STREAM_ERROR)
    {
        domain = "stream";
    }
    else if (err->domain == GST_CORE_ERROR)
    {
        domain = "core";
    }
    else if (err->domain == GST_LIBRARY_ERROR)
    {
        domain = "library";
    }
    /* the audio sink cannot play the codec while the picture runs:
     * playback goes on without sound (servicemp3 does the same) */
    if (err->domain == GST_STREAM_ERROR && err->code == GST_STREAM_ERROR_CODEC_NOT_FOUND &&
        g_dvbAudioSink && g_dvbVideoSink && GST_MESSAGE_SRC(msg) == GST_OBJECT(g_dvbAudioSink))
    {
        fatal = FALSE;
    }
    /* the restart is set already: the errors that follow the first
     * one (internal data stream error, typefind without data) are
     * the same failure */
    else if (g_ps.recover_at)
    {
        fatal = FALSE;
    }
    /* the watched live source broke off (a read error, its own retry with a
     * Range the live server refuses): its EOS follows and the source alone
     * opens the stream again (liveSrcProbe) - no restart of the pipeline */
    else if (liveSrcError(msg))
    {
        fatal = FALSE;
    }
    /* its reconnects used up (5 in a row without data): the end, fatal -
     * a restart would only start the same reconnects again */
    else if (liveSrcUsedUp(msg))
    {
        fatal = TRUE;
    }
    /* a multi-period MPD: the DASH pipeline links only the pads of
     * the first period, dashdemux stops at the next one (not linked).
     * Played on with playbin3 (its dashdemux2 goes through the
     * periods) from where it was */
    else if (isDashPipeline() && g_dash_new_period && !g_dash_pb3_fallback &&
             GST_MESSAGE_SRC(msg) == GST_OBJECT(g_dash.demux) && hasFactory("playbin3"))
    {
        fatal = FALSE;
        g_dash_pb3_fallback = TRUE;
        g_ps.recover_at = getTimestamp() + 300;
        fprintf(stderr, "{\"GST_WARNING\":{\"msg\":\"DASH: a new period, played on with playbin3\"}}\n");
    }
    /* a network stream that played stops on a read error, a 404 of
     * a segment, a broken demux: started again (OpenBh restarts DASH
     * the same way) - at most 3 times, the count starts again after
     * 60 s without an error. Before the open only a server error
     * (5xx: a busy or restarting server), as exteplayer3's open
     * retry. A restart whose new open fails goes on with the
     * restarts left (the network is still down) */
    else if ((g_playback_info.isReady || g_recover_count > 0 || (http >= 500 && http <= 599)) &&
             !g_is_local_file && g_filename && strstr(g_filename, "://") &&
             (err->domain == GST_RESOURCE_ERROR ||
              (err->domain == GST_STREAM_ERROR && err->code != GST_STREAM_ERROR_CODEC_NOT_FOUND &&
               err->code != GST_STREAM_ERROR_TYPE_NOT_FOUND && err->code != GST_STREAM_ERROR_WRONG_TYPE)) &&
             g_recover_count < 3 && 0 == g_ps.recover_at)
    {
        fatal = FALSE;
        ++g_recover_count;
        g_ps.recover_at = getTimestamp() + 1500 * g_recover_count;
        restartSet = TRUE;
    }

    g_autofree gchar *escapedMsg = json_escape(err->message);
    g_autofree gchar *escapedSrc = json_escape(src ? src : "");
    g_fatal_sent = fatal;
    fprintf(stderr, "{\"GST_ERROR\":{\"msg\":\"%s\",\"code\":%i,\"domain\":\"%s\",\"src\":\"%s\",\"http\":%u,\"fatal\":%d}}\n",
            escapedMsg, err->code, domain, escapedSrc, http, fatal ? 1 : 0);
    if (restartSet)
    {
        fprintf(stderr, "{\"GST_WARNING\":{\"msg\":\"stream error, restart %d of 3\",\"restart\":%d}}\n",
                g_recover_count, g_recover_count);
    }

    if (fatal)
    {
        g_playback_info.isPlaying = 0;
        InfoStructChanged();
    }
}

/* a preroll finished: open, PLAYING, --start, seeks */
static void busOnAsyncDone(GstMessage *msg)
{
    if (0 == g_playback_info.isReady && !g_open_sent)
    {
        /* the stream is open (exteplayer3 sends it when its open
         * returns, before the track lists) */
        g_autofree gchar *escapedFile = json_escape(g_filename ? g_filename : "");
        g_open_sent = TRUE;
        fprintf(stderr, "{\"PLAYBACK_OPEN\":{\"OutputName\":\"gstreamer\", \"file\":\"%s\", \"sts\":0}}\n", escapedFile);
        ChaptersFromMp4File();
    }
    liveArm();
    if (g_ts_reseek_sec >= 0 && g_playback_info.isReady && !g_ps.reseek_wait_play)
    {
        /* the TS seek through READY prerolled again: playing, then the
         * seek itself (a flush seek of the paused preroll does not
         * preroll again on every sink, as with --start) */
        if (g_ts_reseek_audio >= 0)
        {
            /* the stream chosen before (a<N>), not the first one again */
            gint now = -1;
            g_object_get(G_OBJECT(g_gst_playbin), "current-audio", &now, NULL);
            if (now == g_ts_reseek_audio)
            {
                g_ts_reseek_audio = -1;
            }
        }
        if (!g_ps.user_paused)
        {
            gst_element_set_state(g_gst_playbin, GST_STATE_PLAYING);
        }
        if (g_ts_reseek_audio >= 0 && !g_ps.user_paused)
        {
            /* the selector commit in the prerolled PAUSED and a flush
             * seek right after it deadlock on 1.28 (tracks.c defers its
             * switches the same way): both once it plays (reseekFinish),
             * a seek meanwhile only takes its place */
            g_ps.reseek_wait_play = TRUE;
        }
        else
        {
            /* paused by the user: the seek now (the picture of the
             * target), only the audio switch waits for PLAYING */
            reseekFinishPaused();
        }
    }
    else if (g_ps.seek_busy && g_ts_reseek_sec < 0)
    {
        /* the flush seek prerolled: the next one may go */
        seekDone();
    }
    g_playback_info.AVSync = 1;
    TracksRefresh();
    InfoStructChanged();
    backend_query_duration(NULL);
    {
        /* the position kept up to date, not sent unasked (exteplayer3
         * sends J only on j): in the preroll the pipeline gives the time
         * of the first subtitle cue or of the live window, the next J
         * then went back (8060 -> 8 ms) */
        int64_t ms = 0;
        (void)backend_query_position(&ms);
    }

    if (0 == g_playback_info.isReady)
    {
        g_playback_info.isReady = 1;
        TracksStartRetries();
        /* a radio title that came before the tracks were known */
        RadioTitleSend();
        /* a network stream still filling its buffer starts at 100 %, a
         * stream without a length (live) at once, as exteplayer3: waiting
         * only puts it behind, and the buffer level never pauses it
         * (busOnBuffering) - E2iPlayer's -d 18000 -s 10240 kept a 2.3 Mbit/s
         * live HLS 28 s without a picture, ServiceApp's -s 8192 a live TS
         * 3 s longer than exteplayer3. A "p" before the open keeps it paused */
        if (g_playback_info.isPaused && (!g_ps.buffering || noLength()) && !g_ps.user_paused)
        {
            if (isDashPipeline() && !dashSinksReady())
            {
                /* PLAYING once both branches have their sink with caps
                 * (dashPlayWaitTick) */
                g_ps.dash_play_wait_since = getTimestamp();
            }
            else
            {
                gst_element_set_state(g_gst_playbin, GST_STATE_PLAYING);
            }
        }
        if (g_start_sec > 0)
        {
            /* --start: the same seek as "gf", once the stream plays
             * (a flush seek of the paused preroll does not preroll
             * again on every sink). Not for live streams (no length). */
            double length = 0.0;
            double start = g_start_sec;
            g_start_sec = 0.0;
            if (0 == backend_query_duration(&length) && length > start)
            {
                backend_seek_absolute(start);
            }
        }
    }
}

/* element messages: missing plugins, redirects, the dvb sink events */
static void busOnElement(GstMessage *msg)
{
    if ( gst_is_missing_plugin_message(msg) )
    {
        g_autofree gchar *description = gst_missing_plugin_message_get_description(msg);
        if( description )
        {
            g_debug("GStreamer plugin [%s] not available!\n", description);
            /* the media type of a missing decoder (video/x-h265): which
             * plugin to install */
            const GstStructure *ms = gst_message_get_structure(msg);
            const gchar *mtype = ms ? gst_structure_get_string(ms, "type") : NULL;
            const gchar *mcaps = "";
            g_autoptr(GstCaps) detail = NULL;
            if (ms && gst_structure_has_field_typed(ms, "detail", GST_TYPE_CAPS))
            {
                gst_structure_get(ms, "detail", GST_TYPE_CAPS, &detail, NULL);
                if (detail && gst_caps_get_size(detail) > 0)
                {
                    mcaps = gst_structure_get_name(gst_caps_get_structure(detail, 0));
                }
            }
            g_autofree gchar *escapedDesc = json_escape(description);
            g_autofree gchar *escapedType = json_escape(mtype ? mtype : "");
            g_autofree gchar *escapedCaps = json_escape(mcaps ? mcaps : "");
            fprintf(stderr, "{\"GST_MISSING_PLUGIN\":{\"msg\":\"%s\",\"type\":\"%s\",\"caps\":\"%s\"}}\n",
                    escapedDesc, escapedType, escapedCaps);
        }
    }
    else
    {
        const GstStructure *msgstruct = gst_message_get_structure(msg);
        if(NULL != msgstruct)
        {
            const gchar *eventname = gst_structure_get_name(msgstruct);
            if( eventname )
            {
                if (!strcmp(eventname, "redirect") && !isDashPipeline())
                {
                    /* a reference movie (MOV) or a playlist element points
                     * to the media: play that (every enigma2 image does) */
                    const gchar *loc = gst_structure_get_string(msgstruct, "new-location");
                    g_autofree gchar *uri = NULL;
                    g_autofree gchar *base = NULL;
                    g_object_get(g_gst_playbin, "current-uri", &base, NULL);
                    if (loc)
                    {
                        uri = gst_uri_is_valid(loc) ? g_strdup(loc) : (base ? gst_uri_join_strings(base, loc) : NULL);
                    }
                    if (uri)
                    {
                        g_autofree gchar *escaped = json_escape(uri);
                        fprintf(stderr, "{\"PLAYBACK_REDIRECT\":{\"uri\":\"%s\"}}\n", escaped);
                        gst_element_set_state(g_gst_playbin, GST_STATE_READY);
                        g_object_set(g_gst_playbin, "uri", uri, NULL);
                        gst_element_set_state(g_gst_playbin, GST_STATE_PLAYING);
                    }
                }
                else if (!strcmp(eventname, "eventSizeChanged") || !strcmp(eventname, "eventSizeAvail"))
                {
                    int aspect = 0;
                    int width  = 0;
                    int height = 0;
                    gst_structure_get_int (msgstruct, "aspect_ratio", &aspect);
                    gst_structure_get_int (msgstruct, "width", &width);
                    gst_structure_get_int (msgstruct, "height", &height);
                    UpdateVideoTrackInf_1(aspect, width, height);
                }
                else if (!strcmp(eventname, "eventFrameRateChanged") || !strcmp(eventname, "eventFrameRateAvail"))
                {
                    int framerate = 0;
                    gst_structure_get_int (msgstruct, "frame_rate", &framerate);
                    UpdateVideoTrackInf_2((unsigned int)framerate);
                }
                else if (!strcmp(eventname, "eventProgressiveChanged") || !strcmp(eventname, "eventProgressiveAvail"))
                {
                    int progressive = 0;
                    gst_structure_get_int (msgstruct, "progressive", &progressive);
                    UpdateVideoTrackInf_3((unsigned int)progressive);
                }
                else if (!strcmp(eventname, "eventGammaChanged"))
                {
                    /* the decoder's transfer (servicemp3: sGamma) */
                    int gamma = 0;
                    gst_structure_get_int(msgstruct, "gamma", &gamma);
                    TracksSetSinkGamma(gamma);
                }
            }
        }
    }
}

/* an empty buffer pauses the stream when it stays empty this long */
#define BUFFER_PAUSE_MS 500

/* main loop: the pause for an empty buffer (busOnBuffering) */
static void bufferPauseTick(void)
{
    GstState st = GST_STATE_NULL;
    if (!g_ps.buffer_low_since || g_ps.buffer_paused || g_ps.user_paused || !g_playback_info.isReady ||
        getTimestamp() - g_ps.buffer_low_since < BUFFER_PAUSE_MS)
    {
        return;
    }
    gst_element_get_state(g_gst_playbin, &st, NULL, 0);
    if (GST_STATE_PLAYING == st && !noLength())
    {
        gst_element_set_state(g_gst_playbin, GST_STATE_PAUSED);
        g_ps.buffer_paused = TRUE;
    }
}

/* the buffer level of a network stream */
static void busOnBuffering(GstMessage *msg)
{
    gint percent = 0;
    GstBufferingMode mode = GST_BUFFERING_STREAM;
    gst_message_parse_buffering (msg, &percent);
    gst_message_parse_buffering_stats (msg, &mode, NULL, NULL, NULL);
    g_playback_info.BufferingPercent = percent;
    g_ps.buffer_live = (GST_BUFFERING_LIVE == mode);
    /* report in steps of 10 % and at 100 % (new key, older readers skip it);
     * not after the final 100 % of a stream that does not wait (bufferingSettle) */
    if (!g_ps.buffer_settled &&
        (percent / 10 != g_ps.buffer_reported / 10 || (100 == percent && 100 != g_ps.buffer_reported)))
    {
        fprintf(stderr, "{\"PLAYBACK_BUFFERING\":{\"percent\":%d}}\n", percent);
        g_ps.buffer_reported = percent;
    }
    /* a live source cannot wait: it would only fall behind */
    if (GST_BUFFERING_LIVE == mode || g_is_local_file || isDashPipeline())
    {
        return;
    }
    if (g_ps.buffer_ignore > 0)
    {
        --g_ps.buffer_ignore;
    }
    /* Several queues report their own level: an HLS with a separate audio
     * rendition (PlutoTV) has a multiqueue per stream besides decodebin's,
     * one of them went to 0 % and back to 100 % within milliseconds at
     * every segment - each 0 % paused the stream, 360 messages and 31
     * audio drops a minute. An empty buffer pauses only when it stays
     * empty (bufferPauseTick): the same queue filling again or any 100 %
     * before that cancels the pause (a queue at its end reports 0 % and
     * nothing more), a 100 % after it plays on. */
    if (percent < 100)
    {
        g_ps.buffering = TRUE;
        /* only an empty buffer pauses: the level always drops while
         * the hardware sinks take what they can */
        if (0 == percent && 0 == g_ps.buffer_ignore && !g_ps.buffer_low_src)
        {
            g_ps.buffer_low_src = GST_MESSAGE_SRC(msg);
            g_ps.buffer_low_since = getTimestamp();
        }
        else if (percent > 0 && GST_MESSAGE_SRC(msg) == g_ps.buffer_low_src && !g_ps.buffer_paused)
        {
            /* it fills again before the pause */
            g_ps.buffer_low_src = NULL;
            g_ps.buffer_low_since = 0;
        }
    }
    else if (g_ps.buffering)
    {
        g_ps.buffering = FALSE;
        g_ps.buffer_low_src = NULL;
        g_ps.buffer_low_since = 0;
        if (g_playback_info.isReady && !g_ps.user_paused &&
            (g_ps.buffer_paused || g_playback_info.isPaused))
        {
            /* also the start that waited for the buffer (ASYNC_DONE);
             * the buffer drains into the sinks at once - the next
             * messages report that, not an empty network */
            gst_element_set_state(g_gst_playbin, GST_STATE_PLAYING);
            g_ps.buffer_ignore = 10;
        }
        g_ps.buffer_paused = FALSE;
    }
}

static gboolean gstBusCall(G_GNUC_UNUSED GstBus *bus, GstMessage *msg)
{
    switch (GST_MESSAGE_TYPE(msg))
    {
    case GST_MESSAGE_TAG:
    {
        g_autoptr(GstTagList) tags = NULL;
        gst_message_parse_tag(msg, &tags);
        if (tags)
        {
            RadioTagsTake(tags);
        }
        break;
    }
    case GST_MESSAGE_STREAM_COLLECTION:
    {
        if (g_is_pb3)
        {
            Pb3TakeCollection(msg);
        }
        break;
    }
    case GST_MESSAGE_STREAMS_SELECTED:
    {
        if (g_is_pb3)
        {
            Pb3TakeSelected(msg);
        }
        break;
    }
    case GST_MESSAGE_TOC:
    {
        g_autoptr(GstToc) toc = NULL;
        gboolean updated = FALSE;
        gst_message_parse_toc(msg, &toc, &updated);
        if (toc)
        {
            ChaptersFromToc(toc);
        }
        break;
    }
    case GST_MESSAGE_STATE_CHANGED:
        busOnStateChanged(msg);
        break;
    case GST_MESSAGE_EOS:
        {
            gint gen = GPOINTER_TO_INT(gst_mini_object_get_qdata(GST_MINI_OBJECT_CAST(msg), g_eos_gen_quark));
            if (gen && gen - 1 < g_eos_accept_from)
            {
                /* posted before the last flush seek ('k-60' / 'gf' near the
                 * end): of the flushed data, the seek brings its own EOS */
                LogDiag("EOS from before the last seek, ignored");
                break;
            }
            if (g_ps.recover_at && g_play_args.set && g_filename)
            {
                /* an error set a restart (recoverTick): it plays on */
                break;
            }
            if (eosWaitStart())
            {
                /* the decoder still plays its buffer: the end comes later */
                break;
            }
            g_playback_info.isPlaying = 0;
            InfoStructChanged();
            break;
        }
    case GST_MESSAGE_ERROR:
        busOnError(msg);
        break;
    case GST_MESSAGE_DURATION:
    {
        /* the length came late or changed (encrypted HLS / DASH, a growing
         * live window): report it again */
        if (g_playback_info.isReady)
        {
            backend_query_duration(NULL);
        }
        break;
    }
    case GST_MESSAGE_STREAM_START:
    {
        TracksMarkDirty();
        break;
    }
    case GST_MESSAGE_ASYNC_DONE:
        busOnAsyncDone(msg);
        break;
    case GST_MESSAGE_ELEMENT:
        busOnElement(msg);
        break;
    case GST_MESSAGE_BUFFERING:
        busOnBuffering(msg);
        break;
    case GST_MESSAGE_CLOCK_LOST:
    {
        /* Get a new clock */
        gst_element_set_state(g_gst_playbin, GST_STATE_PAUSED);
        gst_element_set_state(g_gst_playbin, GST_STATE_PLAYING);
        break;
    }
    case GST_MESSAGE_APPLICATION:
    {
        const GstStructure *msgstruct = gst_message_get_structure(msg);
        if (NULL != msgstruct)
        {
            const gchar *messagename = gst_structure_get_name(msgstruct);
            if (!strcmp(messagename, "subtitle"))
            {
                const gchar *text;
                GstClockTime start = GST_CLOCK_TIME_NONE;
                GstClockTime duration = GST_CLOCK_TIME_NONE;
                gst_structure_get_clock_time(msgstruct, "start", &start);
                gst_structure_get_clock_time(msgstruct, "duration", &duration);
                text = gst_structure_get_string(msgstruct, "text");
                g_autofree gchar *escapedText = json_escape(text);
                fprintf(stderr, "{\"PLAYBACK_SUBTITLE\":{\"start\":%lld, \"duration\":%lld, \"text\":\"%s\"}}\n", (long long)GST_TIME_AS_MSECONDS(start), (long long)GST_TIME_AS_MSECONDS(duration), escapedText);
            }
            else if (!strcmp(messagename, "gsub"))
            {
                /* s_a / s_f of the picture subtitles (-G) */
                GsubBusMessage(msgstruct);
            }
            else if (!strcmp(messagename, LIVE_RECONNECT_MSG))
            {
                liveSrcReconnect(msg);
            }
        }
        break;
    }
    default:
        break;
    }

    return TRUE;
}

void backend_gst_poll(void)
{
    {
        g_autoptr(GstBus) bus = gst_pipeline_get_bus(GST_PIPELINE(g_gst_playbin));
        GstMessage *message = NULL;
        while((message = gst_bus_pop(bus)))
        {
            gstBusCall(bus, message);
            gst_message_unref (message);
        }
    }
    TracksPoll();
    if (g_ps.seek_busy && g_ts_reseek_sec < 0)
    {
        /* the dvb sinks preroll without ASYNC_DONE: the seek is done once
         * the pipeline has settled again; at the latest after 3 s. Not the
         * TS seek through READY: its preroll ends with ASYNC_DONE (the seek
         * after it would go out beside a new one) */
        GstState st = GST_STATE_NULL, pending = GST_STATE_VOID_PENDING;
        gint64 since = getTimestamp() - g_seek_busy_since;
        if (since >= SEEK_BUSY_MAX_MS ||
            (since >= 100 && GST_STATE_CHANGE_SUCCESS == gst_element_get_state(g_gst_playbin, &st, &pending, 0) &&
             GST_STATE_VOID_PENDING == pending))
        {
            seekDone();
        }
    }
    else if (g_ps.seek_busy && g_ts_reseek_sec >= 0 && getTimestamp() - g_seek_busy_since >= SEEK_BUSY_MAX_MS * 3)
    {
        /* the TS seek through READY did not finish (no ASYNC_DONE / no
         * PLAYING): every later seek only retargeted it */
        GstState st = GST_STATE_NULL;
        gst_element_get_state(g_gst_playbin, &st, NULL, 0);
        LogDiag("READY seek not finished, state %s", gst_element_state_get_name(st));
        if (GST_STATE_PLAYING == st)
        {
            reseekFinish();
        }
        else if (GST_STATE_PAUSED == st)
        {
            reseekFinishPaused();
        }
        else
        {
            g_ts_reseek_sec = -1.0;
            g_ts_reseek_audio = -1;
            g_ps.reseek_wait_play = FALSE;
            g_ps.seek_busy = FALSE;
        }
    }
    dashPlayWaitTick();
    pauseCheck();
    eosWaitTick();
    windTick();
    CcTick();
    brTick();
    recoverTick();
    bufferPauseTick();
    liveArmTick();
}

const PlaybackInfo_t* backend_get_playback_info(void)
{
    return &g_playback_info;
}

static gboolean isDashUri(const gchar* uri)
{
    /* only the path counts: HLS/proxy URLs may carry ".mpd" in a parameter */
    const gchar *end = NULL;
    g_autofree gchar *path = NULL;

    if (!uri) return FALSE;
    end = strpbrk(uri, "?#");
    path = g_ascii_strdown(uri, end ? (gssize)(end - uri) : -1);
    /* the pipeline starts with souphttpsrc; local .mpd files go to playbin */
    return (g_str_has_prefix(path, "http://") || g_str_has_prefix(path, "https://")) && g_str_has_suffix(path, ".mpd");
}

static void gstSetBoolIfAvailable(GstElement* element, const gchar* property, gboolean value)
{
    if (!element || !property) return;
    if (g_object_class_find_property(G_OBJECT_GET_CLASS(element), property))
        g_object_set(G_OBJECT(element), property, value, NULL);
}

/* AML boxes don't ship dvbmediasink; probe + fall back. */
static const gchar* pickFactory(const gchar *caller_choice, const gchar *aml_name, const gchar *dvb_name)
{
    if (caller_choice && *caller_choice) return caller_choice;
    g_autoptr(GstElementFactory) f = gst_element_factory_find(aml_name);
    return f ? aml_name : dvb_name;
}

static void dashReset(void)
{
    g_mutex_lock(&g_dash_lock);
    /* the only reference: unref frees it with its pads */
    g_clear_pointer(&g_dash.audioPads, g_ptr_array_unref);
    g_clear_pointer(&g_dash.videoEncoding, g_free);
    g_clear_pointer(&g_dash.audioEncoding, g_free);
    g_clear_pointer(&g_dash.videoCaps, gst_structure_free);
    g_clear_pointer(&g_dash.audioCaps, gst_structure_free);
    g_dash.demux = NULL;
    g_dash.vsink = NULL;
    g_dash.asink = NULL;
    g_dash.audioLinked = -1;
    g_dash.videoLinked = FALSE;
    g_dash.noMorePads = FALSE;
    g_dash.aQueue = NULL;
    g_dash.aParse = NULL;
    g_dash.aFilter = NULL;
    g_dash.videoWidth = 0;
    g_dash.videoHeight = 0;
    g_dash.videoFrameRate = 0;
    g_mutex_unlock(&g_dash_lock);
    g_dash_new_period = FALSE;
}

/* a sink that has its caps (the decoder is set up) */
static gboolean sinkHasCaps(GstElement *sink)
{
    g_autoptr(GstPad) pad = gst_element_get_static_pad(sink, "sink");
    g_autoptr(GstCaps) caps = pad ? gst_pad_get_current_caps(pad) : NULL;
    return caps ? TRUE : FALSE;
}

/*
 * Every linked branch of the DASH pipeline has its sink with caps. ASYNC_DONE
 * can come before the audio branch has data: the video sink then started
 * first and with the driver's AV sync (audio is the master) its first write
 * blocked for good - picture and position stood, the audio ran on (about
 * every second start on a Vu+ Uno 4K SE). Main thread.
 */
static gboolean dashSinksReady(void)
{
    g_autoptr(GstElement) v = NULL;
    g_autoptr(GstElement) a = NULL;
    gboolean ready = TRUE;
    g_mutex_lock(&g_dash_lock);
    if ((g_dash.videoLinked && !g_dash.vsink) || (g_dash.audioLinked >= 0 && !g_dash.asink))
    {
        ready = FALSE;
    }
    if (g_dash.vsink)
    {
        v = GST_ELEMENT(gst_object_ref(g_dash.vsink));
    }
    if (g_dash.asink)
    {
        a = GST_ELEMENT(gst_object_ref(g_dash.asink));
    }
    g_mutex_unlock(&g_dash_lock);
    if (ready && v && !sinkHasCaps(v))
    {
        ready = FALSE;
    }
    if (ready && a && !sinkHasCaps(a))
    {
        ready = FALSE;
    }
    return ready;
}

/* the PLAYING that waited for the DASH sinks: at the latest after 3 s */
static void dashPlayWaitTick(void)
{
    if (0 == g_ps.dash_play_wait_since)
    {
        return;
    }
    if (!g_playback_info.isPaused || g_ps.user_paused)
    {
        /* playing already, or the user paused meanwhile */
        g_ps.dash_play_wait_since = 0;
        return;
    }
    if (dashSinksReady() || getTimestamp() - g_ps.dash_play_wait_since >= 3000)
    {
        g_ps.dash_play_wait_since = 0;
        gst_element_set_state(g_gst_playbin, GST_STATE_PLAYING);
    }
}

/* size and frame rate of the played video; g_dash_lock is held */
static void dashStoreVideoCaps(const GstStructure *s)
{
    guint frameRate = TracksFrameRate(s);
    if (g_dash.videoCaps)
    {
        gst_structure_free(g_dash.videoCaps);
    }
    g_dash.videoCaps = gst_structure_copy(s);
    gst_structure_get_int(s, "width", &g_dash.videoWidth);
    gst_structure_get_int(s, "height", &g_dash.videoHeight);
    if (frameRate > 0)
    {
        g_dash.videoFrameRate = frameRate;
    }
}

/* dashdemux switches representations (720p -> 1080p) on the same pad: keep
 * the size of the played video up to date */
static GstPadProbeReturn dashVideoCapsProbe(G_GNUC_UNUSED GstPad *pad, GstPadProbeInfo *info, G_GNUC_UNUSED gpointer data)
{
    GstEvent *event = GST_PAD_PROBE_INFO_EVENT(info);
    if (event && GST_EVENT_CAPS == GST_EVENT_TYPE(event))
    {
        GstCaps *caps = NULL;
        gst_event_parse_caps(event, &caps);
        if (caps && !gst_caps_is_empty(caps))
        {
            g_mutex_lock(&g_dash_lock);
            dashStoreVideoCaps(gst_caps_get_structure(caps, 0));
            g_mutex_unlock(&g_dash_lock);
            TracksMarkDirty();
        }
    }
    return GST_PAD_PROBE_OK;
}

/* the sink pad template of a (new) sink takes these caps */
static gboolean dashSinkTakes(GstElement *sink, GstCaps *caps)
{
    g_autoptr(GstPad) pad = gst_element_get_static_pad(sink, "sink");
    g_autoptr(GstCaps) tmpl = pad ? gst_pad_get_pad_template_caps(pad) : NULL;
    return tmpl ? gst_caps_can_intersect(tmpl, caps) : TRUE;
}

/* "decoder ! audioconvert ! audioresample" in a bin with ghost pads, for an
 * audio codec the hardware sink does not take; NULL: no decoder */
static GstElement *dashAudioDecoder(GstCaps *caps)
{
    GList *all = gst_element_factory_list_get_elements(GST_ELEMENT_FACTORY_TYPE_DECODER |
                                                       GST_ELEMENT_FACTORY_TYPE_MEDIA_AUDIO, GST_RANK_MARGINAL);
    GList *fit = gst_element_factory_list_filter(all, caps, GST_PAD_SINK, FALSE);
    GstElement *dec = NULL;
    GstElement *bin = NULL;
    GstElement *conv = NULL;
    GstElement *res = NULL;
    fit = g_list_sort(fit, gst_plugin_feature_rank_compare_func);
    if (fit)
    {
        dec = gst_element_factory_create(GST_ELEMENT_FACTORY(fit->data), NULL);
    }
    gst_plugin_feature_list_free(fit);
    gst_plugin_feature_list_free(all);
    conv = gst_element_factory_make("audioconvert", NULL);
    res = gst_element_factory_make("audioresample", NULL);
    if (!dec || !conv || !res)
    {
        /* floating references: sunk, then dropped */
        GstElement *made[] = { dec, conv, res };
        guint i;
        for (i = 0; i < G_N_ELEMENTS(made); ++i)
        {
            if (made[i])
            {
                gst_object_unref(gst_object_ref_sink(made[i]));
            }
        }
        return NULL;
    }
    bin = gst_bin_new(NULL);
    gst_bin_add_many(GST_BIN(bin), dec, conv, res, NULL);
    if (!gst_element_link_many(dec, conv, res, NULL))
    {
        gst_object_unref(gst_object_ref_sink(bin));
        return NULL;
    }
    {
        g_autoptr(GstPad) in = gst_element_get_static_pad(dec, "sink");
        g_autoptr(GstPad) out = gst_element_get_static_pad(res, "src");
        gst_element_add_pad(bin, gst_ghost_pad_new("sink", in));
        gst_element_add_pad(bin, gst_ghost_pad_new("src", out));
    }
    return bin;
}

/*
 * parsebin exposed the elementary stream of a linked adaptation set: add the
 * sink for it. Sinks exist only for streams the MPD really has, so a
 * video-only or audio-only MPD prerolls, and any codec parsebin can parse
 * reaches the sink (which reports a proper error if it cannot decode it).
 */
static void dashParsedPadAdded(GstElement *parsebin, GstPad *pad, gpointer data)
{
    gboolean isVideo = GPOINTER_TO_INT(data);
    g_autoptr(GstCaps) caps = gst_pad_get_current_caps(pad);
    const GstStructure *s = NULL;
    const gchar *media = NULL;
    /* floating until gst_bin_add, then the pipeline's: no autoptr */
    GstElement *sink = NULL;
    GstElement *filter = NULL;
    GstElement *first = NULL;
    g_autoptr(GstPad) sinkpad = NULL;
    const gchar *factory = NULL;

    if (!caps)
    {
        caps = gst_pad_query_caps(pad, NULL);
    }
    if (!caps || gst_caps_is_empty(caps))
    {
        return;
    }
    s = gst_caps_get_structure(caps, 0);
    media = gst_structure_get_name(s);

    {
        /* released at the end of the block: gst_bin_add, the linking and
         * the state changes run without g_dash_lock */
        g_autoptr(GMutexLocker) locker = g_mutex_locker_new(&g_dash_lock);
        if (!g_str_has_prefix(media, isVideo ? "video/" : "audio/") || (isVideo ? g_dash.vsink : g_dash.asink) ||
            (!isVideo && parsebin != g_dash.aParse))
        {
            /* not the stream this branch is for, or already linked; or the
             * parsebin of an audio branch an audio switch just removed (its
             * pad came late: it took the new branch's place, no sound) */
            return;
        }

        factory = isVideo ? g_dash.vsinkFactory : g_dash.asinkFactory;
        sink = gst_element_factory_make(factory, NULL);
        if (!sink)
        {
            /* unlocked before the error message is posted */
            g_clear_pointer(&locker, g_mutex_locker_free);
            GST_ELEMENT_ERROR(parsebin, CORE, MISSING_PLUGIN, ("DASH: sink %s not available", factory), (NULL));
            return;
        }
        /* the pipeline goes to PLAYING on ASYNC_DONE, so the sinks preroll */
        gstSetBoolIfAvailable(sink, "e2-sync",  FALSE);
        gstSetBoolIfAvailable(sink, "e2-async", TRUE);

        /* keep the stream formats the hardware sinks got before */
        if (isVideo && !strcmp(media, "video/x-h264"))
        {
            g_autoptr(GstCaps) fcaps = gst_caps_from_string("video/x-h264,stream-format=avc,alignment=au");
            filter = gst_element_factory_make("capsfilter", NULL);
            g_object_set(G_OBJECT(filter), "caps", fcaps, NULL);
        }
        else if (!isVideo && !strcmp(media, "audio/mpeg"))
        {
            gint mpegversion = 0;
            if (gst_structure_get_int(s, "mpegversion", &mpegversion) && 4 == mpegversion)
            {
                g_autoptr(GstCaps) fcaps = gst_caps_from_string("audio/mpeg,mpegversion=4,framed=true,stream-format=raw");
                filter = gst_element_factory_make("capsfilter", NULL);
                g_object_set(G_OBJECT(filter), "caps", fcaps, NULL);
            }
        }
        if (!isVideo && !filter && !dashSinkTakes(sink, caps))
        {
            /* Opus / Vorbis / FLAC (WebM DASH): decoded, as playbin does */
            filter = dashAudioDecoder(caps);
            if (!filter)
            {
                gst_object_unref(gst_object_ref_sink(sink));
                g_clear_pointer(&locker, g_mutex_locker_free);
                GST_ELEMENT_ERROR(parsebin, CORE, MISSING_PLUGIN, ("DASH: no decoder for %s", media), (NULL));
                return;
            }
        }

        if (isVideo)
        {
            g_dash.vsink = sink;
            g_free(g_dash.videoEncoding);
            g_dash.videoEncoding = g_strdup(media);
            dashStoreVideoCaps(s);
            /* closed captions and the Dolby Vision RPU ride on the video
             * buffers; READY -> PAUSED found no sink yet (it comes here) */
            CcAttach(sink);
        }
        else
        {
            g_dash.asink = sink;
            g_dash.aFilter = filter;
            g_free(g_dash.audioEncoding);
            g_dash.audioEncoding = g_strdup(media);
            g_clear_pointer(&g_dash.audioCaps, gst_structure_free);
            g_dash.audioCaps = gst_structure_copy(s);
        }
    }

    gst_bin_add(GST_BIN(g_gst_playbin), sink);
    first = sink;
    if (filter)
    {
        gst_bin_add(GST_BIN(g_gst_playbin), filter);
        if (!gst_element_link(filter, sink))
        {
            GST_ELEMENT_ERROR(parsebin, CORE, NEGOTIATION, ("DASH: %s cannot be linked to %s", media, factory), (NULL));
        }
        first = filter;
    }
    gst_element_sync_state_with_parent(sink);
    if (filter)
    {
        gst_element_sync_state_with_parent(filter);
    }

    sinkpad = gst_element_get_static_pad(first, "sink");
    if (GST_PAD_LINK_OK != gst_pad_link(pad, sinkpad))
    {
        GST_ELEMENT_ERROR(parsebin, CORE, NEGOTIATION, ("DASH: %s cannot be linked to %s", media, factory), (NULL));
    }
    if (isVideo)
    {
        gst_pad_add_probe(pad, GST_PAD_PROBE_TYPE_EVENT_DOWNSTREAM, dashVideoCapsProbe, NULL, NULL);
    }
    TracksMarkDirty();
}

/* queue ! parsebin behind one dashdemux pad */
static void dashLinkBranch(GstPad *pad, gboolean isVideo)
{
    GstElement *queue = gst_element_factory_make("queue", NULL);
    GstElement *parse = gst_element_factory_make("parsebin", NULL);
    g_autoptr(GstPad) sinkpad = NULL;

    if (!queue || !parse)
    {
        /* floating references: sunk, then dropped */
        if (queue) gst_object_unref(gst_object_ref_sink(queue));
        if (parse) gst_object_unref(gst_object_ref_sink(parse));
        GST_ELEMENT_ERROR(g_dash.demux, CORE, MISSING_PLUGIN, ("DASH: queue/parsebin not available"), (NULL));
        return;
    }
    g_object_set(G_OBJECT(queue),
                 "max-size-buffers", (guint)0,
                 "max-size-bytes", (guint)(isVideo ? 4194304 : 1048576),
                 "max-size-time", (guint64)(5 * GST_SECOND),
                 NULL);
    g_signal_connect(parse, "pad-added", G_CALLBACK(dashParsedPadAdded), GINT_TO_POINTER(isVideo));
    if (!isVideo)
    {
        g_mutex_lock(&g_dash_lock);
        g_dash.aQueue = queue;
        g_dash.aParse = parse;
        g_mutex_unlock(&g_dash_lock);
    }

    gst_bin_add_many(GST_BIN(g_gst_playbin), queue, parse, NULL);
    gst_element_link(queue, parse);
    gst_element_sync_state_with_parent(parse);
    gst_element_sync_state_with_parent(queue);

    sinkpad = gst_element_get_static_pad(queue, "sink");
    if (GST_PAD_LINK_OK != gst_pad_link(pad, sinkpad))
    {
        GST_ELEMENT_ERROR(g_dash.demux, CORE, NEGOTIATION, ("DASH: cannot link %s", GST_PAD_NAME(pad)), (NULL));
    }
}

/* remember the language of an audio adaptation set: later tag events on
 * a played pad replace the one that carried it */
static GstPadProbeReturn dashTagProbe(GstPad *pad, GstPadProbeInfo *info, G_GNUC_UNUSED gpointer data)
{
    GstEvent *event = GST_PAD_PROBE_INFO_EVENT(info);
    if (event && GST_EVENT_TAG == GST_EVENT_TYPE(event) && !g_object_get_data(G_OBJECT(pad), "e2i-lang"))
    {
        GstTagList *tags = NULL;
        gchar *lang = NULL;
        gst_event_parse_tag(event, &tags);
        if (tags && gst_tag_list_get_string(tags, GST_TAG_LANGUAGE_CODE, &lang))
        {
            g_object_set_data_full(G_OBJECT(pad), "e2i-lang", lang, g_free);
            TracksMarkDirty();
        }
    }
    return GST_PAD_PROBE_OK;
}

/*
 * dashdemux exposes one pad per adaptation set (video_NN, audio_NN,
 * subtitle_NN). The first video set and one audio set (-i, default the
 * first) get played; the others stay unlinked, so the demuxer stops
 * downloading them.
 */
static void dashDemuxPadAdded(G_GNUC_UNUSED GstElement *demux, GstPad *pad, G_GNUC_UNUSED gpointer data)
{
    const gchar *name = GST_PAD_NAME(pad);
    gboolean linkVideo = FALSE;
    gboolean linkAudio = FALSE;

    g_mutex_lock(&g_dash_lock);
    if (g_dash.noMorePads)
    {
        /* pads after no-more-pads: the streams of the next period */
        g_dash_new_period = TRUE;
    }
    if (g_str_has_prefix(name, "video") && !g_dash.videoLinked)
    {
        g_dash.videoLinked = TRUE;
        linkVideo = TRUE;
    }
    else if (g_str_has_prefix(name, "audio") && g_dash.audioPads)
    {
        gint idx = (gint)g_dash.audioPads->len;
        gint wanted = g_dash.audioWanted;
        g_ptr_array_add(g_dash.audioPads, gst_object_ref(pad));
        gst_pad_add_probe(pad, GST_PAD_PROBE_TYPE_EVENT_DOWNSTREAM, dashTagProbe, NULL, NULL);
        if (g_dash.audioLinked < 0 && idx == wanted)
        {
            g_dash.audioLinked = idx;
            linkAudio = TRUE;
        }
    }
    g_mutex_unlock(&g_dash_lock);

    if (linkVideo || linkAudio)
    {
        dashLinkBranch(pad, linkVideo);
    }
    TracksMarkDirty();
}

static void dashDemuxNoMorePads(G_GNUC_UNUSED GstElement *demux, G_GNUC_UNUSED gpointer data)
{
    g_autoptr(GstPad) pad = NULL;

    /* the requested audio index does not exist: play the first one */
    g_mutex_lock(&g_dash_lock);
    g_dash.noMorePads = TRUE;
    if (g_dash.audioLinked < 0 && g_dash.audioPads && g_dash.audioPads->len > 0)
    {
        g_dash.audioLinked = 0;
        pad = GST_PAD(gst_object_ref(g_ptr_array_index(g_dash.audioPads, 0)));
    }
    g_mutex_unlock(&g_dash_lock);

    if (pad)
    {
        dashLinkBranch(pad, FALSE);
    }
    TracksMarkDirty();
}

/*
 * Play audio adaptation set i instead of the linked one: the old branch
 * (queue ! parsebin ! [capsfilter !] sink) goes, a new one is built behind
 * the pad of set i - a codec change (AAC -> E-AC-3) gets a fitting branch -
 * and a flush seek to the current position makes dashdemux download the
 * newly linked stream from there (VOD; a live MPD gets no seek). Main
 * thread.
 */
int dashSwitchAudio(int i)
{
    g_autoptr(GstPad) newPad = NULL;
    g_autoptr(GstPad) oldPad = NULL;
    GstElement *old[4] = { NULL, NULL, NULL, NULL };
    int64_t posMs = 0;
    gboolean havePos = FALSE;
    gboolean live = FALSE;
    int k;

    /* before the old sink goes: without video it is the clock */
    havePos = (0 == backend_query_position(&posMs)) ? TRUE : FALSE;
    /* a live MPD (dashdemux gives no length) */
    live = noLength();

    g_mutex_lock(&g_dash_lock);
    if (!g_dash.audioPads || i < 0 || i >= (gint)g_dash.audioPads->len)
    {
        g_mutex_unlock(&g_dash_lock);
        return -1;
    }
    if (i == g_dash.audioLinked)
    {
        g_mutex_unlock(&g_dash_lock);
        return 0;
    }
    newPad = GST_PAD(gst_object_ref(g_ptr_array_index(g_dash.audioPads, i)));
    if (g_dash.audioLinked >= 0)
    {
        oldPad = GST_PAD(gst_object_ref(g_ptr_array_index(g_dash.audioPads, g_dash.audioLinked)));
    }
    /* upstream first: the queue's thread stops before its peers go */
    old[0] = g_dash.aQueue;
    old[1] = g_dash.aParse;
    old[2] = g_dash.aFilter;
    old[3] = g_dash.asink;
    g_dash.aQueue = NULL;
    g_dash.aParse = NULL;
    g_dash.aFilter = NULL;
    g_dash.asink = NULL;
    g_free(g_dash.audioEncoding);
    g_dash.audioEncoding = NULL;
    g_clear_pointer(&g_dash.audioCaps, gst_structure_free);
    g_dash.audioLinked = i;
    g_mutex_unlock(&g_dash_lock);

    if (oldPad)
    {
        g_autoptr(GstPad) peer = gst_pad_get_peer(oldPad);
        if (peer)
        {
            gst_pad_unlink(oldPad, peer);
            /* wake up the old branch first: a dvb sink can sit in its
             * render (device full) and the state change to NULL would wait
             * for it forever */
            gst_pad_send_event(peer, gst_event_new_flush_start());
        }
        gst_clear_object(&oldPad);
    }
    /* nothing may keep using the old sink: the cached dvb audio sink
     * (decoder time, error source) and the bitrate probe on its pad; the
     * probe goes on the new sink once it is there (brDashAudioTick) */
    g_ps.br_audio_cached = FALSE;
    if (old[3] && old[3] == g_dvbAudioSink)
    {
        gst_clear_object(&g_dvbAudioSink);
        g_ps.br_audio_cached = TRUE;
    }
    brDetachSlot(1);
    g_ps.br_audio_wait = TRUE;
    for (k = 0; k < 4; ++k)
    {
        if (old[k])
        {
            gst_element_set_state(old[k], GST_STATE_NULL);
            gst_bin_remove(GST_BIN(g_gst_playbin), old[k]);
        }
    }

    dashLinkBranch(newPad, FALSE);

    if (live)
    {
        /* never a seek in a live manifest, it breaks dashdemux (servicemp3
         * does the same): the RECONFIGURE event of the new link restarts
         * the download of the set, which stopped as not-linked, at the
         * position of the other streams */
        gst_pad_send_event(newPad, gst_event_new_reconfigure());
    }
    else
    {
        /* the new set was not linked, so dashdemux did not download it.
         * To the nearest segment start: the one before replayed up to a
         * segment (dashsw_2sets 7.6 -> 6.0 s with 2 s segments) */
        backend_seek_absolute_snap(havePos ? posMs / 1000.0 : 0.0, SEEK_SNAP_NEAREST);
    }
    TracksMarkDirty();
    return 0;
}

/* WebM DASH: one Representation for the whole play (DrmMpdWebm) */
static void dashFixRate(GstElement *demux)
{
    GParamSpec *ps = DrmMpdWebm() ? g_object_class_find_property(G_OBJECT_GET_CLASS(demux), "connection-speed") : NULL;
    if (ps && G_TYPE_UINT == ps->value_type)
    {
        /* kbit/s: the best Representation the -M limit leaves */
        g_object_set(G_OBJECT(demux), "connection-speed", (guint)1000000, NULL);
    }
}

static GstElement* createDashPlaybackPipeline(const gchar* uri, const gchar *videosink, const gchar *audiosink)
{
    GstElement *pipeline = gst_pipeline_new("dash-player");
    GstElement *src = gst_element_factory_make("souphttpsrc", "dashsrc");
    GstElement *demux = gst_element_factory_make("dashdemux", "d");

    if (!pipeline || !src || !demux)
    {
        g_warning("[gstplayer2] DASH pipeline: souphttpsrc or dashdemux missing");
        /* floating references: sunk, then dropped */
        if (pipeline) gst_object_unref(gst_object_ref_sink(pipeline));
        if (src) gst_object_unref(gst_object_ref_sink(src));
        if (demux) gst_object_unref(gst_object_ref_sink(demux));
        return NULL;
    }

    dashReset();
    g_mutex_lock(&g_dash_lock);
    g_dash.demux = demux;
    g_dash.audioPads = g_ptr_array_new_with_free_func(gst_object_unref);
    g_dash.audioWanted = g_audio_idx >= 0 ? g_audio_idx : 0;
    g_dash.vsinkFactory = pickFactory(videosink, "dreamvideosink", "dvbvideosink");
    g_dash.asinkFactory = (audiosink && *audiosink) ? audiosink : "dvbaudiosink";
    g_mutex_unlock(&g_dash_lock);

    g_object_set(G_OBJECT(src), "location", uri, "timeout", HTTP_TIMEOUT_S, "retries", HTTP_RETRIES, NULL);
    g_object_set(G_OBJECT(demux), "presentation-delay", "6s", NULL);
    if (g_dash.maxWidth > 0 && g_dash.maxHeight > 0)
    {
        g_object_set(G_OBJECT(demux), "max-video-width", (guint)g_dash.maxWidth, "max-video-height", (guint)g_dash.maxHeight, NULL);
    }
    dashFixRate(demux);

    gst_bin_add_many(GST_BIN(pipeline), src, demux, NULL);
    if (!gst_element_link(src, demux))
    {
        g_warning("[gstplayer2] DASH pipeline: cannot link souphttpsrc to dashdemux");
        gst_object_unref(gst_object_ref_sink(pipeline));
        dashReset();
        return NULL;
    }
    g_signal_connect(demux, "pad-added", G_CALLBACK(dashDemuxPadAdded), NULL);
    g_signal_connect(demux, "no-more-pads", G_CALLBACK(dashDemuxNoMorePads), NULL);
    return pipeline;
}

/* E-AC-3 sync frame at d: its length in bytes, 0 when it is none (bsid 11..16;
 * AC-3 is left to GStreamer's own typefinder) */
/* AC-3 frame sizes in 16-bit words, per frmsizecod / 2, for 48 / 44.1 / 32 kHz */
static const guint16 g_ac3_words[3][19] = {
    { 64, 80, 96, 112, 128, 160, 192, 224, 256, 320, 384, 448, 512, 640, 768, 896, 1024, 1152, 1280 },
    { 69, 87, 104, 121, 139, 174, 208, 243, 278, 348, 417, 487, 557, 696, 835, 975, 1114, 1253, 1393 },
    { 96, 120, 144, 168, 192, 240, 288, 336, 384, 480, 576, 672, 768, 960, 1152, 1344, 1536, 1728, 1920 },
};

/* the length of the (E-)AC-3 sync frame at d (6 bytes), 0 if none;
 * *eac3 TRUE for an E-AC-3 frame */
static guint Ac3FrameLen(const guint8 *d, gboolean *eac3)
{
    guint bsid = d[5] >> 3;
    if (0x0B != d[0] || 0x77 != d[1] || bsid > 16)
    {
        return 0;
    }
    *eac3 = bsid > 10;
    if (*eac3)
    {
        return ((((guint)d[2] & 0x07) << 8) | d[3]) * 2 + 2;
    }
    if (bsid > 8 || (d[4] >> 6) > 2 || (d[4] & 0x3F) > 37)
    {
        return 0;
    }
    /* 44.1 kHz: odd frmsizecod one word more */
    return (g_ac3_words[d[4] >> 6][(d[4] & 0x3F) >> 1] + ((1 == (d[4] >> 6)) ? (d[4] & 1) : 0)) * 2;
}

/* a raw E-AC-3 file (.eac3 / .ec3): GStreamer's ac3 typefinder gave up on
 * one with Atmos / 7.1 (an AC-3 core or E-AC-3 independent frame, then
 * E-AC-3 dependent frames) - "could not determine type". Six sync frames in
 * a row within the first 4 KB, at least one of them E-AC-3; plain AC-3 is
 * left to GStreamer's own typefinder */
static void Eac3TypeFind(GstTypeFind *tf, gpointer data)
{
    guint64 off;
    (void)data;
    for (off = 0; off < 4096; ++off)
    {
        const guint8 *d = gst_type_find_peek(tf, off, 6);
        guint64 pos = off;
        int frames = 0;
        gboolean anyEac3 = FALSE;
        if (!d)
        {
            return;
        }
        while (frames < 6)
        {
            const guint8 *f = gst_type_find_peek(tf, pos, 6);
            gboolean eac3 = FALSE;
            guint len = f ? Ac3FrameLen(f, &eac3) : 0;
            if (!len)
            {
                break;
            }
            anyEac3 |= eac3;
            pos += len;
            ++frames;
        }
        if (6 == frames && anyEac3)
        {
            gst_type_find_suggest_simple(tf, GST_TYPE_FIND_MAXIMUM, "audio/x-eac3", "framed", G_TYPE_BOOLEAN, FALSE, NULL);
            return;
        }
    }
}

void backend_init(int *argc, char **argv[], const int sfd)
{
    g_eos_gen_quark = g_quark_from_static_string("gst2-seek-gen");
    g_atomic_int_set(&g_sfd, sfd);
    gst_init(argc, argv);
    /* --key: the CENC decryptor for decodebin / parsebin */
    CencRegister();
    {
        g_autoptr(GstCaps) caps = gst_caps_new_empty_simple("audio/x-eac3");
        gst_type_find_register(NULL, "gstplayer2-eac3", GST_RANK_PRIMARY + 1, Eac3TypeFind, "eac3,ec3", caps, NULL, NULL);
    }
}

/* --key kid:key (ClearKey), before backend_init */
int backend_add_key(const char *arg)
{
    return CencAddKey(arg) ? 0 : -1;
}

/*
 * playbin3: the caps on which uridecodebin3 stops decoding. decodebin3 only
 * stops at raw caps by default and plugs software decoders (avdec_h264) in
 * front of the receiver's sinks, which take the compressed streams: the
 * sink pad templates of the video and audio sink are added, plus the
 * subtitle formats subsink takes. A CEA-608 stream (MOV c608) as well:
 * without it decodebin3 looks for a caption decoder (missing plugin), the
 * stream never reaches subsink and CcStreamBuffer gets nothing. WebVTT of
 * Matroska / WebM comes as application/x-subtitle-unknown (no decoder).
 */
static GstCaps *Pb3StopCaps(const gchar *videosink, const gchar *audiosink)
{
    const gchar *names[2];
    GstCaps *caps = gst_caps_from_string("video/x-raw(ANY); audio/x-raw(ANY); text/x-raw(ANY); "
        "subpicture/x-dvb; subpicture/x-pgs; subpicture/x-dvd; video/x-dvd-subpicture; subpicture/x-xsub; "
        "closedcaption/x-cea-608; application/x-subtitle-unknown");
    int k;
    names[0] = pickFactory(videosink, "dreamvideosink", "dvbvideosink");
    names[1] = (audiosink && *audiosink) ? audiosink : "dvbaudiosink";
    for (k = 0; k < 2; ++k)
    {
        g_autoptr(GstElementFactory) f = gst_element_factory_find(names[k]);
        const GList *t;
        if (!f)
        {
            continue;
        }
        for (t = gst_element_factory_get_static_pad_templates(f); t; t = t->next)
        {
            GstStaticPadTemplate *tmpl = (GstStaticPadTemplate *)t->data;
            if (GST_PAD_SINK == tmpl->direction)
            {
                caps = gst_caps_merge(caps, gst_static_caps_get(&tmpl->static_caps));
            }
        }
    }
    return caps;
}

/* playbin3: -M for hlsdemux2 / dashdemux2 (and the legacy demuxers) */
/* ac3parse names its output after the first frame: E-AC-3 whose independent
 * substream is an AC-3 core (bsid 6, 7.1 / Atmos as E-AC-3 dependent frames)
 * left it as audio/x-ac3 with the dependent frames still in the stream, the
 * sink took it as AC-3 and played the 5.1 core. Input E-AC-3 stays E-AC-3. */
typedef struct
{
    guint64 units;    /* frames that start a block of audio (AC-3 core / independent) */
    guint64 frames;   /* all frames, the dependent ones too */
} Ac3RawTime_t;

/* a raw E-AC-3 file with an AC-3 core: ac3parse gives every frame 32 ms,
 * the dependent ones (the 7.1 / Atmos part) too - its times run at twice the
 * speed. The times scaled by units / frames; a dependent frame belongs to
 * the frame before it (no time of its own) */
static GstPadProbeReturn Ac3RawTimeProbe(G_GNUC_UNUSED GstPad *pad, GstPadProbeInfo *info, gpointer data)
{
    Ac3RawTime_t *t = data;
    GstBuffer *buf = GST_PAD_PROBE_INFO_BUFFER(info);
    guint8 head[6];
    gboolean dependent;
    if (!buf || gst_buffer_extract(buf, 0, head, sizeof(head)) != sizeof(head) || 0x0B != head[0] || 0x77 != head[1])
    {
        return GST_PAD_PROBE_OK;
    }
    dependent = (head[5] >> 3) > 10 && 1 == (head[2] >> 6);
    buf = gst_buffer_make_writable(buf);
    if (dependent)
    {
        GST_BUFFER_PTS(buf) = GST_CLOCK_TIME_NONE;
        GST_BUFFER_DTS(buf) = GST_CLOCK_TIME_NONE;
        GST_BUFFER_DURATION(buf) = 0;
    }
    else if (GST_CLOCK_TIME_IS_VALID(GST_BUFFER_PTS(buf)) && t->frames > t->units)
    {
        /* ac3parse's time counts the frames before this one, the real
         * time only the units before it */
        GST_BUFFER_PTS(buf) = gst_util_uint64_scale(GST_BUFFER_PTS(buf), t->units, t->frames);
        GST_BUFFER_DTS(buf) = GST_BUFFER_PTS(buf);
    }
    t->frames++;
    if (!dependent)
    {
        t->units++;
    }
    GST_PAD_PROBE_INFO_DATA(info) = buf;
    return GST_PAD_PROBE_OK;
}

static GstPadProbeReturn Ac3ParseCapsProbe(GstPad *pad, GstPadProbeInfo *info, gpointer data)
{
    GstEvent *ev = GST_PAD_PROBE_INFO_EVENT(info);
    GstCaps *caps = NULL;
    g_autoptr(GstPad) sinkPad = NULL;
    g_autoptr(GstCaps) inCaps = NULL;
    GstCaps *out;
    if (!ev || GST_EVENT_CAPS != GST_EVENT_TYPE(ev))
    {
        return GST_PAD_PROBE_OK;
    }
    gst_event_parse_caps(ev, &caps);
    if (!caps || gst_caps_is_empty(caps) || !gst_structure_has_name(gst_caps_get_structure(caps, 0), "audio/x-ac3"))
    {
        return GST_PAD_PROBE_OK;
    }
    /* only with a caps event over the link (push mode, a demuxer in front):
     * a raw file pulled through typefind stays AC-3 - as E-AC-3 the sink
     * never reached its end there */
    sinkPad = gst_element_get_static_pad(GST_ELEMENT(data), "sink");
    inCaps = sinkPad ? gst_pad_get_current_caps(sinkPad) : NULL;
    if (!inCaps || gst_caps_is_empty(inCaps))
    {
        /* a raw file pulled through typefind: E-AC-3 when the typefinder
         * found E-AC-3 frames (Eac3TypeFind) - ac3parse then counts every
         * dependent frame as 32 ms of its own, Ac3RawTimeProbe fixes the
         * times (as E-AC-3 without it the sink played to twice the length) */
        g_autoptr(GstPad) peer = sinkPad ? gst_pad_get_peer(sinkPad) : NULL;
        g_autoptr(GstElement) up = peer ? gst_pad_get_parent_element(peer) : NULL;
        g_autoptr(GstCaps) found = NULL;
        if (up && g_object_class_find_property(G_OBJECT_GET_CLASS(up), "caps"))
        {
            g_object_get(up, "caps", &found, NULL);
        }
        if (!found || gst_caps_is_empty(found) ||
            !gst_structure_has_name(gst_caps_get_structure(found, 0), "audio/x-eac3"))
        {
            return GST_PAD_PROBE_OK;
        }
        if (!g_object_get_data(G_OBJECT(pad), "gst2-raw-time"))
        {
            g_object_set_data(G_OBJECT(pad), "gst2-raw-time", GINT_TO_POINTER(1));
            gst_pad_add_probe(pad, GST_PAD_PROBE_TYPE_BUFFER, Ac3RawTimeProbe, g_new0(Ac3RawTime_t, 1), g_free);
        }
    }
    else if (!gst_structure_has_name(gst_caps_get_structure(inCaps, 0), "audio/x-eac3"))
    {
        return GST_PAD_PROBE_OK;
    }
    out = gst_caps_copy(caps);
    gst_structure_set_name(gst_caps_get_structure(out, 0), "audio/x-eac3");
    GST_PAD_PROBE_INFO_DATA(info) = gst_event_new_caps(out);
    gst_caps_unref(out);
    gst_event_unref(ev);
    return GST_PAD_PROBE_OK;
}

/* deep-element-added of playbin / playbin3 and of the DASH pipeline (parsebin) */
static void Ac3ParseHook(GstBin *bin, GstBin *subBin, GstElement *element, gpointer data)
{
    GstElementFactory *factory = gst_element_get_factory(element);
    (void)bin;
    (void)subBin;
    (void)data;
    if (factory && !strcmp(gst_plugin_feature_get_name(GST_PLUGIN_FEATURE(factory)), "ac3parse"))
    {
        g_autoptr(GstPad) src = gst_element_get_static_pad(element, "src");
        if (src)
        {
            gst_pad_add_probe(src, GST_PAD_PROBE_TYPE_EVENT_DOWNSTREAM, Ac3ParseCapsProbe, element, NULL);
        }

    }
}

/*
 * Blu-ray (HDMV) programs in MPEG-TS / M2TS: tsdemux calls stream type 0x81
 * E-AC-3 unless an AC-3 descriptor says otherwise (on a Blu-ray 0x81 is
 * AC-3, E-AC-3 is 0x84), and makes no pad at all for 0x82 (DTS) - the track
 * was missing, exteplayer3 plays it. The PMT on its way in: 0x81 gets an
 * AC-3 descriptor (bsid 8), 0x82 becomes 0x8a (DTS of the generic table)
 */
#define TS_HDMV_MAX_PMT 16

typedef struct
{
    guint16 pmtPid[TS_HDMV_MAX_PMT];
    guint nPmt;
    /* push mode: a PAT / PMT packet cut by the end of a buffer is held back
     * and goes downstream in front of the next buffer, so it is fixed whole
     * (tsdemux takes a section version once: the unfixed copy would win).
     * synced: the next buffer's first packet starts at skip (packets of ps) */
    gboolean synced;
    guint ps;
    gsize skip;
    guint8 carry[188];
    gsize carryLen;
} TsHdmv_t;

static guint32 Crc32Mpeg(const guint8 *d, gsize n)
{
    guint32 crc = 0xFFFFFFFF;
    gsize i;
    for (i = 0; i < n; i++)
    {
        int b;
        crc ^= (guint32)d[i] << 24;
        for (b = 0; b < 8; b++)
        {
            crc = (crc & 0x80000000) ? (crc << 1) ^ 0x04C11DB7 : crc << 1;
        }
    }
    return crc;
}

/* the PMT section at s with room bytes up to the end of its packet: TRUE
 * when it was changed. A section longer than its packet (more than 183
 * bytes, continued in the next packets) is left as it is */
static gboolean TsHdmvPmtFix(guint8 *s, gsize room)
{
    guint secLen;
    guint piLen;
    guint pos;
    guint end;
    gboolean hdmv = FALSE;
    gboolean changed = FALSE;
    guint32 crc;
    if (room < 16 || 0x02 != s[0])
    {
        return FALSE;
    }
    secLen = ((s[1] & 0x0F) << 8) | s[2];
    if (secLen < 13 || 3 + secLen > room)
    {
        return FALSE;
    }
    end = 3 + secLen - 4;
    piLen = ((s[10] & 0x0F) << 8) | s[11];
    if (12 + piLen > end)
    {
        return FALSE;
    }
    for (pos = 12; pos + 2 <= 12 + piLen; pos += 2 + s[pos + 1])
    {
        if (0x05 == s[pos] && s[pos + 1] >= 4 && pos + 6 <= 12 + piLen && !memcmp(s + pos + 2, "HDMV", 4))
        {
            hdmv = TRUE;
        }
    }
    if (!hdmv)
    {
        return FALSE;
    }
    pos = 12 + piLen;
    while (pos + 5 <= end)
    {
        guint esLen = ((s[pos + 3] & 0x0F) << 8) | s[pos + 4];
        guint d;
        gboolean ac3Desc = FALSE;
        if (pos + 5 + esLen > end)
        {
            break;
        }
        for (d = pos + 5; d + 2 <= pos + 5 + esLen; d += 2 + s[d + 1])
        {
            if (0x81 == s[d])
            {
                ac3Desc = TRUE;
            }
        }
        if (0x82 == s[pos])
        {
            s[pos] = 0x8A;
            changed = TRUE;
        }
        else if (0x81 == s[pos] && !ac3Desc && 3 + secLen + 5 <= room &&
                 !memcmp(s + 3 + secLen, "\xFF\xFF\xFF\xFF\xFF", 5))
        {
            /* only into stuffing: bytes after the section may be the
             * start of the next one */
            /* the ATSC AC-3 descriptor: sample rate code 0, bsid 8 */
            static const guint8 ac3[5] = { 0x81, 0x03, 0x08, 0x00, 0x00 };
            guint at = pos + 5 + esLen;
            memmove(s + at + sizeof(ac3), s + at, 3 + secLen - at);
            memcpy(s + at, ac3, sizeof(ac3));
            esLen += sizeof(ac3);
            s[pos + 3] = (guint8)((s[pos + 3] & 0xF0) | (esLen >> 8));
            s[pos + 4] = (guint8)(esLen & 0xFF);
            secLen += sizeof(ac3);
            s[1] = (guint8)((s[1] & 0xF0) | (secLen >> 8));
            s[2] = (guint8)(secLen & 0xFF);
            end += sizeof(ac3);
            changed = TRUE;
        }
        pos += 5 + esLen;
    }
    if (changed)
    {
        crc = Crc32Mpeg(s, 3 + secLen - 4);
        s[3 + secLen - 4] = (guint8)(crc >> 24);
        s[3 + secLen - 3] = (guint8)(crc >> 16);
        s[3 + secLen - 2] = (guint8)(crc >> 8);
        s[3 + secLen - 1] = (guint8)crc;
    }
    return changed;
}

/* the first packet start in d: its offset, *ps 188 / 192; -1 if none */
static gssize TsFirstPacket(const guint8 *d, gsize n, guint *ps)
{
    gsize i;
    for (i = 0; i < 192 && i + 192 * 2 < n; i++)
    {
        if (0x47 == d[i] && 0x47 == d[i + 188] && 0x47 == d[i + 376])
        {
            *ps = 188;
            return (gssize)i;
        }
        if (0x47 == d[i] && 0x47 == d[i + 192] && 0x47 == d[i + 384])
        {
            *ps = 192;
            return (gssize)i;
        }
    }
    return -1;
}

/* a PAT (PID 0) or a PMT PID the PAT named */
static gboolean TsHdmvPsiPid(const TsHdmv_t *st, guint pid)
{
    guint i;
    if (0 == pid)
    {
        return TRUE;
    }
    for (i = 0; i < st->nPmt; i++)
    {
        if (st->pmtPid[i] == pid)
        {
            return TRUE;
        }
    }
    return FALSE;
}

/* a flush, a new segment, EOS: the next buffer is no continuation (a piece
 * held back is an incomplete packet, tsdemux would drop it as well) */
static void TsHdmvResync(TsHdmv_t *st)
{
    st->synced = FALSE;
    st->skip = 0;
    st->carryLen = 0;
}

/* the whole packets from first (every ps bytes) up to end: the PMT PIDs of
 * a PAT, the PMTs fixed */
static void TsHdmvFix(TsHdmv_t *st, guint8 *data, gsize first, gsize end, guint ps)
{
    gsize pos;
    guint i;
    for (pos = first; pos + 188 <= end; pos += ps)
    {
        guint8 *p = data + pos;
        guint pid = ((p[1] & 0x1F) << 8) | p[2];
        guint afc = (p[3] >> 4) & 3;
        gsize off = 4;
        guint8 *s;
        if (0x47 != p[0] || !(p[1] & 0x40) || !(afc & 1))
        {
            continue;
        }
        if (afc & 2)
        {
            off += 1 + p[4];
        }
        if (off + 1 >= 188 || off + 1 + p[off] >= 188)
        {
            continue;
        }
        s = p + off + 1 + p[off];
        if (0 == pid && 0x00 == s[0])
        {
            /* PAT: the PMT PIDs */
            guint secLen;
            guint k;
            if ((gsize)(s - p) + 3 > 188)
            {
                continue;
            }
            secLen = ((s[1] & 0x0F) << 8) | s[2];
            if ((gsize)(s - p) + 3 + secLen > 188 || secLen < 9)
            {
                continue;
            }
            for (k = 8; k + 4 <= 3 + secLen - 4; k += 4)
            {
                guint prog = (s[k] << 8) | s[k + 1];
                guint pmt = ((s[k + 2] & 0x1F) << 8) | s[k + 3];
                gboolean known = FALSE;
                if (!prog)
                {
                    continue;
                }
                for (i = 0; i < st->nPmt; i++)
                {
                    known = known || st->pmtPid[i] == pmt;
                }
                if (!known && st->nPmt < TS_HDMV_MAX_PMT)
                {
                    st->pmtPid[st->nPmt++] = (guint16)pmt;
                }
            }
            continue;
        }
        for (i = 0; i < st->nPmt; i++)
        {
            if (st->pmtPid[i] == pid)
            {
                TsHdmvPmtFix(s, 188 - (gsize)(s - p));
                break;
            }
        }
    }
}

/*
 * The sink pad of tsdemux. Pull mode (a local file): tsdemux pulls by
 * offset, the buffers are only read and fixed in place. Push mode (http,
 * a file through queue2): the buffers are cut anywhere (4096-byte blocks); a
 * PAT / PMT packet cut by the end of one is held back and sent with the next
 * one (a new buffer: the piece, then the data, the timestamps and flags of
 * the data, its offset moved back), so every PAT / PMT reaches tsdemux whole
 * and fixed. Other cut packets go on as they are.
 */
static GstPadProbeReturn TsHdmvProbe(G_GNUC_UNUSED GstPad *pad, GstPadProbeInfo *info, gpointer data)
{
    TsHdmv_t *st = data;
    GstPadProbeType type = GST_PAD_PROBE_INFO_TYPE(info);
    gboolean push = !(type & GST_PAD_PROBE_TYPE_PULL);
    GstBuffer *buf;
    GstMapInfo map;
    gboolean want = FALSE;
    guint ps = 188;
    gssize first = -1;
    gsize pos = 0;
    gsize size = 0;
    gsize len = 0;
    guint8 head[3] = { 0, 0, 0 };

    if (type & (GST_PAD_PROBE_TYPE_EVENT_DOWNSTREAM | GST_PAD_PROBE_TYPE_EVENT_FLUSH))
    {
        GstEvent *ev = GST_PAD_PROBE_INFO_EVENT(info);
        if (ev && (GST_EVENT_FLUSH_STOP == GST_EVENT_TYPE(ev) || GST_EVENT_SEGMENT == GST_EVENT_TYPE(ev) ||
                   GST_EVENT_STREAM_START == GST_EVENT_TYPE(ev) || GST_EVENT_EOS == GST_EVENT_TYPE(ev)))
        {
            TsHdmvResync(st);
        }
        return GST_PAD_PROBE_OK;
    }
    if (type & GST_PAD_PROBE_TYPE_BUFFER_LIST)
    {
        /* not followed packet by packet: a piece held back goes in front */
        if (st->carryLen)
        {
            GstBufferList *list = gst_buffer_list_make_writable(GST_PAD_PROBE_INFO_BUFFER_LIST(info));
            GstBuffer *piece = gst_buffer_new_allocate(NULL, st->carryLen, NULL);
            GST_PAD_PROBE_INFO_DATA(info) = list;
            if (piece)
            {
                gst_buffer_fill(piece, 0, st->carry, st->carryLen);
                gst_buffer_list_insert(list, 0, piece);
            }
        }
        TsHdmvResync(st);
        return GST_PAD_PROBE_OK;
    }
    buf = GST_PAD_PROBE_INFO_BUFFER(info);
    if (!buf)
    {
        return GST_PAD_PROBE_OK;
    }
    if (push && GST_BUFFER_IS_DISCONT(buf))
    {
        TsHdmvResync(st);
    }
    if (push && st->carryLen)
    {
        /* the piece held back, then the rest of its packet */
        gsize n = gst_buffer_get_size(buf);
        GstBuffer *joined = gst_buffer_new_allocate(NULL, st->carryLen + n, NULL);
        if (joined && gst_buffer_map(joined, &map, GST_MAP_WRITE))
        {
            memcpy(map.data, st->carry, st->carryLen);
            gst_buffer_extract(buf, 0, map.data + st->carryLen, n);
            gst_buffer_unmap(joined, &map);
            gst_buffer_copy_into(joined, buf, (GstBufferCopyFlags)(GST_BUFFER_COPY_FLAGS | GST_BUFFER_COPY_TIMESTAMPS), 0, -1);
            GST_BUFFER_OFFSET(joined) = (GST_BUFFER_OFFSET_IS_VALID(buf) && GST_BUFFER_OFFSET(buf) >= st->carryLen)
                                        ? GST_BUFFER_OFFSET(buf) - st->carryLen : GST_BUFFER_OFFSET_NONE;
            gst_buffer_unref(buf);
            buf = joined;
            GST_PAD_PROBE_INFO_DATA(info) = buf;
            st->skip = 0;
        }
        else
        {
            /* no memory: the piece is lost like a cut packet */
            if (joined)
            {
                gst_buffer_unref(joined);
            }
            TsHdmvResync(st);
        }
        st->carryLen = 0;
    }
    if (!gst_buffer_map(buf, &map, GST_MAP_READ))
    {
        return GST_PAD_PROBE_OK;
    }
    size = map.size;
    if (push && st->synced && st->skip >= size)
    {
        /* all of it inside the packet that started before */
        st->skip -= size;
        gst_buffer_unmap(buf, &map);
        return GST_PAD_PROBE_OK;
    }
    if (push && st->synced && 0x47 == map.data[st->skip])
    {
        /* also a buffer too small to find the packets in */
        first = (gssize)st->skip;
        ps = st->ps;
    }
    else
    {
        first = TsFirstPacket(map.data, size, &ps);
        st->synced = first >= 0;
        st->ps = ps;
    }
    for (pos = (gsize)first; first >= 0 && pos + 188 <= size; pos += ps)
    {
        const guint8 *p = map.data + pos;
        if (0x47 == p[0] && (p[1] & 0x40) && TsHdmvPsiPid(st, ((p[1] & 0x1F) << 8) | p[2]))
        {
            want = TRUE;
        }
    }
    /* pos: the first packet that is not whole in this buffer */
    if (first >= 0 && pos < size)
    {
        len = size - pos;
        memcpy(head, map.data + pos, MIN(len, sizeof(head)));
    }
    gst_buffer_unmap(buf, &map);
    if (want)
    {
        buf = gst_buffer_make_writable(buf);
        GST_PAD_PROBE_INFO_DATA(info) = buf;
        if (gst_buffer_map(buf, &map, GST_MAP_READWRITE))
        {
            TsHdmvFix(st, map.data, (gsize)first, size, ps);
            gst_buffer_unmap(buf, &map);
        }
    }
    if (!push || first < 0)
    {
        return GST_PAD_PROBE_OK;
    }
    if (0 == len)
    {
        st->skip = pos - size;
        return GST_PAD_PROBE_OK;
    }
    if (len >= sizeof(head) && !(0x47 == head[0] && (head[1] & 0x40) && TsHdmvPsiPid(st, ((head[1] & 0x1F) << 8) | head[2])))
    {
        /* any other packet goes on cut, tsdemux joins it */
        st->skip = pos + ps - size;
        return GST_PAD_PROBE_OK;
    }
    /* the start of a PAT / PMT (or too little to tell): held back */
    gst_buffer_extract(buf, pos, st->carry, len);
    st->carryLen = len;
    st->skip = 0;
    if (0 == pos)
    {
        return GST_PAD_PROBE_DROP;
    }
    buf = gst_buffer_make_writable(buf);
    GST_PAD_PROBE_INFO_DATA(info) = buf;
    gst_buffer_resize(buf, 0, (gssize)pos);
    GST_BUFFER_OFFSET_END(buf) = GST_BUFFER_OFFSET_IS_VALID(buf) ? GST_BUFFER_OFFSET(buf) + pos : GST_BUFFER_OFFSET_NONE;
    return GST_PAD_PROBE_OK;
}

/* deep-element-added of playbin / playbin3 */
static void TsDemuxHook(G_GNUC_UNUSED GstBin *bin, G_GNUC_UNUSED GstBin *subBin, GstElement *element, G_GNUC_UNUSED gpointer data)
{
    GstElementFactory *factory = gst_element_get_factory(element);
    if (factory && !strcmp(gst_plugin_feature_get_name(GST_PLUGIN_FEATURE(factory)), "tsdemux"))
    {
        g_autoptr(GstPad) sink = gst_element_get_static_pad(element, "sink");
        if (sink)
        {
            gst_pad_add_probe(sink, (GstPadProbeType)(GST_PAD_PROBE_TYPE_BUFFER | GST_PAD_PROBE_TYPE_BUFFER_LIST |
                              GST_PAD_PROBE_TYPE_EVENT_DOWNSTREAM | GST_PAD_PROBE_TYPE_EVENT_FLUSH),
                              TsHdmvProbe, g_new0(TsHdmv_t, 1), g_free);
        }
    }
}

/*
 * H.264 avcC with more than one SPS or PPS (ffmpeg writes the parameter sets
 * of a TS twice when it remuxes it to MKV / MP4): dvbvideosink reads exactly
 * one of each, took the second SPS for the PPS ("codec_data too short") and
 * set no codec_data - no picture under playbin, an early EOS without audio
 * (playbin3's h264parse builds a new avcC). The record with the first SPS and
 * the first PPS (and the High profile extension); further parameter sets
 * still reach the decoder in-band. NULL: one of each, or not a valid record
 */
static GstBuffer *AvcCFirstSets(const guint8 *d, gsize len)
{
    gsize pos = 6, spsPos = 0, ppsPos = 0;
    guint spsLen = 0, ppsLen = 0, nSps, nPps, i;
    GstBuffer *out;
    GstMapInfo map;
    gsize n;
    if (len < 7 || 1 != d[0])
    {
        return NULL;
    }
    nSps = d[5] & 0x1f;
    for (i = 0; i < nSps; i++)
    {
        guint l;
        if (pos + 2 > len)
        {
            return NULL;
        }
        l = ((guint)d[pos] << 8) | d[pos + 1];
        if (pos + 2 + l > len)
        {
            return NULL;
        }
        if (0 == i)
        {
            spsPos = pos + 2;
            spsLen = l;
        }
        pos += 2 + l;
    }
    if (pos >= len)
    {
        return NULL;
    }
    nPps = d[pos++];
    for (i = 0; i < nPps; i++)
    {
        guint l;
        if (pos + 2 > len)
        {
            return NULL;
        }
        l = ((guint)d[pos] << 8) | d[pos + 1];
        if (pos + 2 + l > len)
        {
            return NULL;
        }
        if (0 == i)
        {
            ppsPos = pos + 2;
            ppsLen = l;
        }
        pos += 2 + l;
    }
    if (nSps < 1 || nPps < 1 || (1 == nSps && 1 == nPps) || !spsLen || !ppsLen)
    {
        return NULL;
    }
    n = 5 + 1 + 2 + spsLen + 1 + 2 + ppsLen + (len - pos);
    out = gst_buffer_new_allocate(NULL, n, NULL);
    if (!out || !gst_buffer_map(out, &map, GST_MAP_WRITE))
    {
        if (out)
        {
            gst_buffer_unref(out);
        }
        return NULL;
    }
    memcpy(map.data, d, 5);
    n = 5;
    map.data[n++] = 0xe1;
    map.data[n++] = (guint8)(spsLen >> 8);
    map.data[n++] = (guint8)spsLen;
    memcpy(map.data + n, d + spsPos, spsLen);
    n += spsLen;
    map.data[n++] = 1;
    map.data[n++] = (guint8)(ppsLen >> 8);
    map.data[n++] = (guint8)ppsLen;
    memcpy(map.data + n, d + ppsPos, ppsLen);
    n += ppsLen;
    memcpy(map.data + n, d + pos, len - pos);
    gst_buffer_unmap(out, &map);
    LogDiag("h264: avcC with %u SPS / %u PPS, the first of each to the sink", nSps, nPps);
    return out;
}

static GstPadProbeReturn AvcCSinkProbe(GstPad *pad, GstPadProbeInfo *info, gpointer data)
{
    GstEvent *ev = GST_PAD_PROBE_INFO_EVENT(info);
    GstCaps *caps = NULL;
    const GstStructure *s;
    GstBuffer *cd = NULL;
    GstBuffer *one = NULL;
    GstMapInfo map;
    GstCaps *out;
    (void)pad;
    (void)data;
    if (!ev || GST_EVENT_CAPS != GST_EVENT_TYPE(ev))
    {
        return GST_PAD_PROBE_OK;
    }
    gst_event_parse_caps(ev, &caps);
    if (!caps || gst_caps_is_empty(caps))
    {
        return GST_PAD_PROBE_OK;
    }
    s = gst_caps_get_structure(caps, 0);
    if (!gst_structure_has_name(s, "video/x-h264") ||
        !gst_structure_get(s, "codec_data", GST_TYPE_BUFFER, &cd, NULL) || !cd)
    {
        return GST_PAD_PROBE_OK;
    }
    if (gst_buffer_map(cd, &map, GST_MAP_READ))
    {
        one = AvcCFirstSets(map.data, map.size);
        gst_buffer_unmap(cd, &map);
    }
    gst_buffer_unref(cd);
    if (!one)
    {
        return GST_PAD_PROBE_OK;
    }
    out = gst_caps_copy(caps);
    gst_caps_set_simple(out, "codec_data", GST_TYPE_BUFFER, one, NULL);
    gst_buffer_unref(one);
    GST_PAD_PROBE_INFO_DATA(info) = gst_event_new_caps(out);
    gst_caps_unref(out);
    gst_event_unref(ev);
    return GST_PAD_PROBE_OK;
}

/* deep-element-added of playbin / playbin3 and of the DASH pipeline: the
 * receiver's video sink */
static void AvcCSinkHook(G_GNUC_UNUSED GstBin *bin, G_GNUC_UNUSED GstBin *subBin, GstElement *element, G_GNUC_UNUSED gpointer data)
{
    GstElementFactory *factory = gst_element_get_factory(element);
    const gchar *name = factory ? gst_plugin_feature_get_name(GST_PLUGIN_FEATURE(factory)) : NULL;
    if (name && (!strcmp(name, "dvbvideosink") || !strcmp(name, "dreamvideosink")))
    {
        g_autoptr(GstPad) sink = gst_element_get_static_pad(element, "sink");
        if (sink)
        {
            gst_pad_add_probe(sink, GST_PAD_PROBE_TYPE_EVENT_DOWNSTREAM, AvcCSinkProbe, NULL, NULL);
        }
    }
}

/*
 * Subtitle streams the pipelines leave out, given caps they take (marked, so
 * tracks.c / closedcaptions.c still know what they are):
 *  - CEA-608 of MOV / MP4 (closedcaption/x-cea-608): playbin knows no such
 *    stream type and drops the pad ("unknown type"), playbin3's text chain
 *    got no buffers: text/x-raw with gst2-cea608 = the format
 *  - playbin3: WebVTT of Matroska (application/x-subtitle-unknown) found no
 *    "decoder" in parsebin and decodebin3 left the stream out: text/x-raw
 *    with gst2-webvtt
 * NULL: other caps
 */
static GstCaps *SubPadCaps(const GstCaps *caps)
{
    const GstStructure *s;
    const gchar *id;
    if (!caps || gst_caps_is_empty(caps))
    {
        return NULL;
    }
    s = gst_caps_get_structure(caps, 0);
    if (gst_structure_has_name(s, "closedcaption/x-cea-608"))
    {
        const gchar *format = gst_structure_get_string(s, "format");
        return gst_caps_new_simple("text/x-raw", "gst2-cea608", G_TYPE_STRING, format ? format : "s334-1a", NULL);
    }
    id = gst_structure_get_string(s, "codec-id");
    if (!isPlaybin3() || !gst_structure_has_name(s, "application/x-subtitle-unknown") ||
        (id && strcmp(id, "D_WEBVTT/SUBTITLES") && strcmp(id, "S_TEXT/WEBVTT")))
    {
        return NULL;
    }
    return gst_caps_new_simple("text/x-raw", "format", G_TYPE_STRING, "utf8", "gst2-webvtt", G_TYPE_BOOLEAN, TRUE, NULL);
}

static GstPadProbeReturn SubPadProbe(G_GNUC_UNUSED GstPad *pad, GstPadProbeInfo *info, G_GNUC_UNUSED gpointer data)
{
    GstEvent *ev = GST_PAD_PROBE_INFO_EVENT(info);
    GstCaps *caps = NULL;
    GstCaps *out;
    if (!ev || GST_EVENT_CAPS != GST_EVENT_TYPE(ev))
    {
        return GST_PAD_PROBE_OK;
    }
    gst_event_parse_caps(ev, &caps);
    out = SubPadCaps(caps);
    if (out)
    {
        GST_PAD_PROBE_INFO_DATA(info) = gst_event_new_caps(out);
        gst_caps_unref(out);
        gst_event_unref(ev);
    }
    return GST_PAD_PROBE_OK;
}

/* before the pad-added handler of (uri)decodebin / parsebin (connected when
 * the demuxer was added): they decide on the caps stored on the pad */
static void SubPadAdded(G_GNUC_UNUSED GstElement *demux, GstPad *pad, G_GNUC_UNUSED gpointer data)
{
    g_autoptr(GstCaps) caps = NULL;
    GstCaps *out;
    if (!g_str_has_prefix(GST_PAD_NAME(pad), "subtitle"))
    {
        return;
    }
    caps = gst_pad_get_current_caps(pad);
    out = SubPadCaps(caps);
    if (out)
    {
        GstEvent *ev = gst_event_new_caps(out);
        gst_pad_store_sticky_event(pad, ev);
        gst_event_unref(ev);
        gst_caps_unref(out);
    }
    gst_pad_add_probe(pad, GST_PAD_PROBE_TYPE_EVENT_DOWNSTREAM, SubPadProbe, NULL, NULL);
}

static void GsubPadAdded(G_GNUC_UNUSED GstElement *demux, GstPad *pad, G_GNUC_UNUSED gpointer data)
{
    GsubWatchDemuxPad(pad);
}

/* deep-element-added of playbin / playbin3 */
static void SubDemuxHook(G_GNUC_UNUSED GstBin *bin, G_GNUC_UNUSED GstBin *subBin, GstElement *element,
                         G_GNUC_UNUSED gpointer data)
{
    GstElementFactory *factory = gst_element_get_factory(element);
    const gchar *name = factory ? gst_plugin_feature_get_name(GST_PLUGIN_FEATURE(factory)) : "";
    if (!strcmp(name, "qtdemux") || (isPlaybin3() && !strcmp(name, "matroskademux")))
    {
        g_signal_connect(element, "pad-added", G_CALLBACK(SubPadAdded), NULL);
    }
    if (!strcmp(name, "qtdemux"))
    {
        /* CENC without fragments: the info from the moov */
        CencMoovWatch(element);
    }
    if (GsubEnabled() && !strcmp(name, "matroskademux"))
    {
        /* VobSub: the palette of the idx comes as an event on its pad */
        g_signal_connect(element, "pad-added", G_CALLBACK(GsubPadAdded), NULL);
    }
}

static void Pb3ElementAdded(GstBin *bin, GstBin *subBin, GstElement *element, gpointer data)
{
    (void)bin;
    (void)subBin;
    (void)data;
    if (g_str_has_prefix(GST_OBJECT_NAME(element), "dashdemux"))
    {
        dashFixRate(element);
    }
    if (g_dash.maxWidth > 0 && g_dash.maxHeight > 0 &&
        g_object_class_find_property(G_OBJECT_GET_CLASS(element), "max-video-width") &&
        g_object_class_find_property(G_OBJECT_GET_CLASS(element), "max-video-height"))
    {
        g_object_set(G_OBJECT(element), "max-video-width", (guint)g_dash.maxWidth,
                     "max-video-height", (guint)g_dash.maxHeight, NULL);
    }
}

/* 0 playbin, 1 playbin3 */
int backend_set_playbin3(const int mode)
{
    g_use_pb3 = (mode > 0) ? 1 : 0;
    return 0;
}

static gboolean hasFactory(const gchar *name)
{
    g_autoptr(GstElementFactory) f = gst_element_factory_find(name);
    return f ? TRUE : FALSE;
}

/* the state of the stream before: everything a new stream starts without */
static void playStateReset(void)
{
    g_atomic_int_set(&g_ts_demux_eos, 0);
    g_ts_reseek_sec = -1.0;
    g_ts_reseek_audio = -1;
    TracksReset();
    CcReset();
    brDetach();
    RadioReset();
    liveReset();
    g_last_pos_ms = -1;
    g_ps = PLAY_STATE_START;
}

/* playbin or playbin3 (on request, or a multi-period MPD after the DASH
 * pipeline met its next period). DASH plays with the own DASH pipeline in
 * both modes: dashdemux2 (GStreamer 1.28) waits minutes for the live edge
 * and does not end a VOD by itself; GSTPLAYER2_PB3_DASH=1 gives DASH to
 * playbin3 again */
static void choosePipeline(const gchar *filename)
{
    gboolean dash = isDashUri(filename);
    const gchar *pb3Dash = g_getenv("GSTPLAYER2_PB3_DASH");
    gboolean pb3 = (g_use_pb3 == 1);
    if (pb3 && dash && !(pb3Dash && '1' == pb3Dash[0]))
    {
        pb3 = FALSE;
    }
    /* -x with a WebM video (YouTube's VP9 + m4a): playbin3 - playbin's
     * suburi bin played 2160p VP9 with picture stops of up to 1.7 s in
     * every run, playbin3 without */
    if (g_webm_pair && g_audio_uri)
    {
        pb3 = TRUE;
    }
    g_is_pb3 = FALSE;
    if (pb3 || (g_dash_pb3_fallback && dash))
    {
        if (hasFactory("playbin3"))
        {
            g_is_pb3 = TRUE;
        }
        else
        {
            /* a warning, not a missing plugin: playback goes on (E2iPlayer
             * shows a missing plugin as a hint for the format) */
            fprintf(stderr, "{\"GST_WARNING\":{\"msg\":\"playbin3 missing, playing with playbin\"}}\n");
        }
    }
    /* which pipeline plays (front ends ignore it, logs and tests read it) */
    fprintf(stderr, "{\"PLAYBIN\":{\"v\":%d}}\n", g_is_pb3 ? 3 : 2);
}

/* the own DASH pipeline: built, prerolling */
static int playDash(const gchar *filename, const gchar *videosink, const gchar *audiosink)
{
    g_gst_playbin = createDashPlaybackPipeline(filename, videosink, audiosink);
    if (!g_gst_playbin) return -1;
    g_signal_connect(g_gst_playbin, "deep-element-added", G_CALLBACK(Ac3ParseHook), NULL);
    g_signal_connect(g_gst_playbin, "deep-element-added", G_CALLBACK(AvcCSinkHook), NULL);
    if (g_ptr_http_header_fields)
    {
        g_autoptr(GstElement) dashsrc = gst_bin_get_by_name(GST_BIN(g_gst_playbin), "dashsrc");
        if (dashsrc)
        {
            gstApplyHttpHeaders(dashsrc);
        }
        g_signal_connect(g_gst_playbin, "deep-element-added", G_CALLBACK(gstDeepElementAddedCallback), NULL);
    }
    {
        g_autoptr(GstBus) bus = gst_pipeline_get_bus(GST_PIPELINE(g_gst_playbin));
        gst_bus_set_sync_handler(bus, gstBusSyncHandler, NULL, NULL);
    }
    gst_element_set_state(g_gst_playbin, GST_STATE_PAUSED);
    g_playback_info.isReady          = 0;
    g_playback_info.isPlaying        = 1;
    g_playback_info.isPaused         = 0;
    g_playback_info.BufferingPercent = -1;
    ChangeSpeed(TRUE, 1.0);
    InfoStructChanged();
    return 0;
}

/* a uri for playbin: a uri as it is, a path made absolute */
static gchar *pathToUri(const gchar *path)
{
    if (gst_uri_is_valid(path))
    {
        return g_strdup(path);
    }
    if (g_path_is_absolute(path))
    {
        return g_filename_to_uri(path, NULL, NULL);
    }
    {
        g_autofree gchar *cwd = g_get_current_dir();
        g_autofree gchar *tmp = g_build_filename(cwd, path, NULL);
        return g_filename_to_uri(tmp, NULL, NULL);
    }
}

/*
 * playbin, -x: playbin asks its sinks only for the main stream's caps and
 * decodes everything of the suburi - AAC came as PCM, AC-3 / E-AC-3 would
 * lose the passthrough. The suburi stops at what the sinks take, as the main
 * stream does (the stop caps of playbin3).
 */
static gboolean SubUriAutoplugContinue(GstElement *udb, G_GNUC_UNUSED GstPad *pad, GstCaps *caps, gpointer data)
{
    g_autofree gchar *uri = NULL;
    g_autofree gchar *audioUri = NULL;
    g_object_get(udb, "uri", &uri, NULL);
    audioUri = g_audio_uri ? pathToUri(g_audio_uri) : NULL;
    if (!uri || !audioUri || strcmp(uri, audioUri))
    {
        return TRUE;
    }
    return gst_caps_can_intersect(caps, (GstCaps *)data) ? FALSE : TRUE;
}

/* deep-element-added of playbin with -x */
static void SubUriHook(G_GNUC_UNUSED GstBin *bin, G_GNUC_UNUSED GstBin *subBin, GstElement *element,
                       G_GNUC_UNUSED gpointer data)
{
    GstElementFactory *factory = gst_element_get_factory(element);
    if (!factory || strcmp(gst_plugin_feature_get_name(GST_PLUGIN_FEATURE(factory)), "uridecodebin") ||
        GST_OBJECT_PARENT(element) != GST_OBJECT(g_gst_playbin) ||
        g_object_get_data(G_OBJECT(element), "gst2-autoplug"))
    {
        /* once: playbin adds its uridecodebin again after every READY */
        return;
    }
    g_object_set_data(G_OBJECT(element), "gst2-autoplug", GINT_TO_POINTER(1));
    g_signal_connect_data(element, "autoplug-continue", G_CALLBACK(SubUriAutoplugContinue),
                          Pb3StopCaps(g_play_args.vsink, g_play_args.asink), (GClosureNotify)(void (*)(void))gst_caps_unref, 0);
}

int backend_play(gchar *filename, gchar *download_buffer_path, guint64 ring_buffer_max_size, gint64 buffer_duration, gint buffer_size, StrPair_t **http_header_fields, gchar *videosink, gchar *audiosink, gboolean subtitles_enabled)
{
    if (0 != backend_stop())
    {
        /* the old pipeline did not go to NULL: a second one beside it would
         * fight for the decoders and its threads would write into the new
         * pipeline's state */
        return -1;
    }
    memset(&g_eos_fix, 0, sizeof(g_eos_fix));
    /* kept for a restart after a stream error (recoverTick) */
    g_play_args.set = TRUE;
    g_play_args.path = download_buffer_path;
    g_play_args.ringSize = ring_buffer_max_size;
    g_play_args.duration = buffer_duration;
    g_play_args.size = buffer_size;
    g_play_args.headers = http_header_fields;
    g_play_args.vsink = videosink;
    g_play_args.asink = audiosink;
    g_play_args.subtitles = subtitles_enabled;
    playStateReset();
    g_filename               = filename;
    g_download_buffer_path   = download_buffer_path;
    g_ptr_http_header_fields = http_header_fields;

    GstPlayFlags flags = g_playbin_flags;
    gboolean live_datagram = g_str_has_prefix(filename, "udp://") || g_str_has_prefix(filename, "rtp://");

    {
        /* keys in the MPD / HLS playlists; HLS CENC then plays through the
         * playlist proxy. A restart passes the proxy URI: kept, not freed */
        static gchar *s_prepared = NULL;
        gchar *prepared = g_audio_uri ? DrmPairMpd(filename, g_audio_uri, &g_webm_pair) : NULL;
        if (prepared)
        {
            /* the audio is in the MPD now (a restart plays the MPD alone).
             * playbin3: the own DASH pipeline (dashdemux) brings new pads
             * on a fast forward seek of its SegmentBase streams and stops
             * (not linked) */
            g_clear_pointer(&g_audio_uri, g_free);
            g_dash_pb3_fallback = TRUE;
        }
        else
        {
            gboolean redirected = FALSE;
            prepared = DrmPrepare(filename, &redirected);
            if (filename != g_restart_uri)
            {
                /* the redirect target holds a token of the server's
                 * session: a restart asks the first URI again */
                g_free(g_restart_uri);
                g_restart_uri = redirected ? g_strdup(filename) : NULL;
            }
        }
        if (prepared)
        {
            gchar *old = s_prepared;
            s_prepared = prepared;
            filename = prepared;
            g_filename = filename;
            g_free(old);
        }
    }

    choosePipeline(filename);

    /* playbin auto-plug stalls the HW video sink on MPEG-DASH/fMP4
     * (pts_video freezes after preroll). Build an explicit pipeline.
     * playbin3 plays DASH itself. */
    if (!g_is_pb3 && isDashUri(filename))
    {
        if (g_audio_uri)
        {
            /* the MPD has its own audio adaptation sets */
            fprintf(stderr, "{\"GST_WARNING\":{\"msg\":\"-x is not used with a DASH manifest\"}}\n");
        }
        return playDash(filename, videosink, audiosink);
    }

    g_gst_playbin = gst_element_factory_make(g_is_pb3 ? "playbin3" : "playbin", "gst-player");
    if (g_gst_playbin)
    {
        g_signal_connect(g_gst_playbin, "deep-element-added", G_CALLBACK(mqCapHook), NULL);
        g_signal_connect(g_gst_playbin, "deep-element-added", G_CALLBACK(SubDemuxHook), NULL);
        g_signal_connect(g_gst_playbin, "deep-element-added", G_CALLBACK(TsDemuxHook), NULL);
        g_signal_connect(g_gst_playbin, "deep-element-added", G_CALLBACK(AvcCSinkHook), NULL);
    }
    if(g_gst_playbin && g_is_pb3)
    {
        /* compressed streams to the receiver's sinks, no software decoders
         * for what the sinks take */
        g_autoptr(GstCaps) stop = Pb3StopCaps(videosink, audiosink);
        g_autoptr(GstElement) udb = gst_bin_get_by_name(GST_BIN(g_gst_playbin), "uridecodebin3");
        if (udb)
        {
            g_object_set(G_OBJECT(udb), "caps", stop, NULL);
        }
        /* no NATIVE_AUDIO (like playbin): audio decoded in software (Vorbis
         * gives F32) still needs audioconvert in front of dvbaudiosink */
        g_signal_connect(g_gst_playbin, "deep-element-added", G_CALLBACK(Pb3ElementAdded), NULL);
        g_signal_connect(g_gst_playbin, "deep-element-added", G_CALLBACK(Ac3ParseHook), NULL);
    }
    if(g_gst_playbin)
    {
        if (!g_is_pb3 && g_audio_uri)
        {
            g_signal_connect(g_gst_playbin, "deep-element-added", G_CALLBACK(SubUriHook), NULL);
        }
        if (!g_is_pb3)
        {
            /* playbin3 has no *-changed signals: stream collections instead */
            TracksConnectPlaybin(g_gst_playbin);
            g_signal_connect(g_gst_playbin, "deep-element-added", G_CALLBACK(tsEosHook), NULL);
            g_signal_connect(g_gst_playbin, "deep-element-added", G_CALLBACK(Ac3ParseHook), NULL);
        }
        if( strstr(filename, "://") )
        {
            /* also without -H: ssl-strict, timeout and retries */
            g_signal_connect(g_gst_playbin, "notify::source", G_CALLBACK(gstSourceChangedCallback), NULL);
            g_signal_connect(g_gst_playbin, "source-setup", G_CALLBACK(liveSrcSetup), NULL);
            g_signal_connect(g_gst_playbin, "deep-element-added", G_CALLBACK(gstDeepElementAddedCallback), NULL);


            if (!live_datagram && (0 < ring_buffer_max_size || 0 <= buffer_duration || 0 <= buffer_size))
            {
                if(g_download_buffer_path && strlen(g_download_buffer_path) && ring_buffer_max_size)
                {
                    /* use progressive download buffering */
                    flags |= GST_PLAY_FLAG_DOWNLOAD;
                    g_signal_connect(G_OBJECT(g_gst_playbin), "element-added", G_CALLBACK(gsElementAddedCallback), NULL);
                    /* limit file size */
                    g_object_set(g_gst_playbin, "ring-buffer-max-size", (guint64)(ring_buffer_max_size * 1024L), NULL);
                }
                /*
                 * regardless whether or not we configured a progressive download file, use a buffer as well
                 * (progressive download might not work for all formats)
                 */
                flags |= GST_PLAY_FLAG_BUFFERING;
                /* -d / -s instead of playbin's default 2 s / 2 MB. -d 0 (the
                 * default of ServiceApp's setting) keeps the 2 s: 0 is no time
                 * limit for queue2, only the size counts - a live stream or a
                 * file without a length fills -s 8192 at its own bit rate and
                 * the start waited about 40 s for 100 % */
                if(buffer_duration > 0)
                {
                    g_object_set(G_OBJECT(g_gst_playbin), "buffer-duration", buffer_duration * GST_SECOND, NULL);
                }
                if(buffer_size >= 0)
                {
                    /* buffer_size should be set in KB */
                    g_object_set(G_OBJECT(g_gst_playbin), "buffer-size", buffer_size*1024, NULL);
                }
            }
        }
        else
        {
            g_object_set(g_gst_playbin, "buffer-size", (gint)0, NULL);
            g_is_local_file = TRUE;
            {
                /* the forced flags of MKV subtitle tracks (no GStreamer tag) */
                g_autofree gchar *path = g_str_has_prefix(filename, "file://") ? g_filename_from_uri(filename, NULL, NULL)
                                                                                : g_strdup(filename);
                TracksForcedFromFile(path);
            }
        }

        {
            g_autoptr(GstBus) bus = gst_pipeline_get_bus(GST_PIPELINE(g_gst_playbin));
            gst_bus_set_sync_handler(bus, gstBusSyncHandler, NULL, NULL);
        }

        {
            g_autofree gchar *uri = pathToUri(filename);

            g_debug ("%s", uri);
            if(g_iptv_download_timeout > 0)
            {
                g_fileFd = open(filename, O_RDONLY);
            }
            if(g_iptv_download_timeout > 0 && g_fileFd >= 0)
            {
                g_autofree gchar *fduri = g_strdup_printf ("ifd://%d", g_fileFd);
                g_signal_connect(g_gst_playbin, "deep-element-added", G_CALLBACK(gstDeepElementAddedCallback), NULL);
                g_object_set(G_OBJECT (g_gst_playbin), "uri", fduri, NULL);
            }
            else
            {
                g_object_set(G_OBJECT (g_gst_playbin), "uri", uri, NULL);
            }
            if (g_audio_uri)
            {
                /* -x: the sound of a stream whose video comes without it
                 * (YouTube, HLS with a separate audio rendition); playbin
                 * plays the streams of its suburi like the main ones, in
                 * sync on one clock (servicemp3 does the same for YouTube) */
                g_autofree gchar *audioUri = pathToUri(g_audio_uri);
                g_object_set(G_OBJECT (g_gst_playbin), "suburi", audioUri, NULL);
            }

            if (subtitles_enabled)
            {
                g_subsink = gst_element_factory_make("subsink", NULL);
                if (g_subsink)
                {
                    flags |= GST_PLAY_FLAG_TEXT;
                    g_signal_connect (g_subsink, "new-buffer", G_CALLBACK (gstCBsubtitleAvail), NULL);
                    /* a TS carries picture subtitles too: a sink that refuses
                     * them ends the whole stream (not-negotiated), take them
                     * and drop them
                     */
                    /* ASS / SSA as the demuxer gives them (exteplayer3's
                     * S_TEXT/ASS, the dialogue fields are taken off here),
                     * a CEA-608 stream (MOV c608) for the caption decoder,
                     * WebVTT in Matroska / WebM that matroskademux does not
                     * know (application/x-subtitle-unknown, 1.28 without the
                     * codec id: a structure with the id is no superset and
                     * the stream was never linked). Not
                     * application/x-subtitle-vtt: HLS / DASH give whole
                     * WebVTT documents, subparse times their cues
                     * (X-TIMESTAMP-MAP) */
                    g_autoptr(GstCaps) subcaps = gst_caps_from_string("text/plain; text/x-plain; text/x-raw; text/x-pango-markup; "
                        "application/x-ssa; application/x-ass; closedcaption/x-cea-608; "
                        "subpicture/x-dvb; subpicture/x-pgs; subpicture/x-dvd; video/x-dvd-subpicture; subpicture/x-xsub; "
                        "application/x-subtitle-unknown");
                    g_object_set (G_OBJECT (g_subsink), "caps", subcaps, NULL);
                    /* the receiver times the subtitles: a synced sink blocks the
                     * text stream on cues far off the video clock (WebVTT of a
                     * live stream), and with it the switch to new pads */
                    g_object_set (G_OBJECT (g_subsink), "sync", FALSE, NULL);
                    g_signal_connect (g_subsink, "notify::sync", G_CALLBACK (gstCBsubsinkSync), NULL);
                    GsubAttachSink(g_subsink);
                    g_object_set (G_OBJECT (g_gst_playbin), "text-sink", g_subsink, NULL);
                    if (!g_is_pb3)
                    {
                        g_object_set (G_OBJECT (g_gst_playbin), "current-text", -1, NULL);
                    }
                }
                else
                {
                    printf("sorry, can't play subtitles: missing gst-plugin-subsink\n");
                }
            }
            g_object_set(G_OBJECT (g_gst_playbin), "flags", flags, NULL);

            /* new sinks are floating: playbin sinks the reference */
            if (videosink != NULL)
            {
                GstElement *vsink = gst_element_factory_make(videosink, NULL);
                g_object_set(G_OBJECT (g_gst_playbin), "video-sink", vsink, NULL);
            }
            else if (g_is_pb3)
            {
                /* playbin plugs the receiver's sink itself (rank), playbin3
                 * leaves it to autovideosink, which drops it and takes a
                 * fakesink: no picture while the decoder plays */
                GstElement *vsink = gst_element_factory_make(pickFactory(NULL, "dreamvideosink", "dvbvideosink"), NULL);
                if (vsink)
                {
                    g_object_set(G_OBJECT (g_gst_playbin), "video-sink", vsink, NULL);
                }
            }
            if (audiosink != NULL)
            {
                GstElement *asink = gst_element_factory_make(audiosink, NULL);
                g_object_set(G_OBJECT (g_gst_playbin), "audio-sink", asink, NULL);
            }
            else if (g_is_pb3)
            {
                GstElement *asink = gst_element_factory_make("dvbaudiosink", NULL);
                if (asink)
                {
                    g_object_set(G_OBJECT (g_gst_playbin), "audio-sink", asink, NULL);
                }
            }
        }

        /* Datagram sources only deliver buffers in PLAYING. Waiting for
         * preroll here leaves a live UDP transport stream paused forever. */
        g_playback_info.isReady = 0;
        gst_element_set_state(g_gst_playbin, live_datagram ? GST_STATE_PLAYING : GST_STATE_PAUSED);
        g_playback_info.isPlaying = 1;
        g_playback_info.isPaused = 0;
        g_playback_info.BufferingPercent = -1;
        ChangeSpeed(TRUE, 1.0);
        InfoStructChanged();
        return 0;
    }
    return -1;
}

/* main loop: the restart after a stream error, and the count back to 0
 * after a minute of playing */
static void recoverTick(void)
{
    gint64 now = getTimestamp();
    if (g_ps.recover_at && now >= g_ps.recover_at && g_play_args.set && g_filename)
    {
        gint64 at = g_last_pos_ms;
        /* a "p" stays: playStateReset forgets it */
        gboolean paused = g_ps.user_paused;
        g_ps.recover_at = 0;
        g_ps.recover_ok_since = 0;
        /* a VOD stream goes on where it was (as --start), a live one at the
         * live edge */
        if (!noLength() && at > 0)
        {
            g_start_sec = at / 1000.0;
        }
        if (0 == backend_play(g_restart_uri ? g_restart_uri : g_filename, g_play_args.path, g_play_args.ringSize, g_play_args.duration,
                              g_play_args.size, g_play_args.headers, g_play_args.vsink, g_play_args.asink, g_play_args.subtitles) &&
            paused)
        {
            /* as a "p" before the open: the preroll stays paused */
            g_ps.user_paused = TRUE;
            g_playback_info.isPaused = 1;
            InfoStructChanged();
        }
        return;
    }
    if (g_recover_count > 0 && !g_ps.recover_at && g_playback_info.isReady && !g_playback_info.isPaused)
    {
        if (0 == g_ps.recover_ok_since)
        {
            g_ps.recover_ok_since = now;
        }
        else if (now - g_ps.recover_ok_since >= 60000)
        {
            g_recover_count = 0;
        }
    }
}

/* only async-signal-safe calls: the main thread hangs inside GStreamer */
static void StopWatchdogFired(int signum)
{
    static const char msg[] = "{\"PLAYBACK_STOP\":{\"sts\":-1, \"stop_hang\":1}}\n";
    ssize_t ret;
    (void)signum;
    if (g_stop_opening)
    {
        /* the open hangs in the source (a server that does not answer):
         * PLAYBACK_STOP is out already, exteplayer3 exits with 11 here */
        _exit(GP2_EXIT_QUIT_OPENING);
    }
    ret = write(g_log_err_fd, msg, sizeof(msg) - 1);
    (void)ret;
    /* _exit runs no atexit: the last lines now, with why it ended */
    LogRingWrite("gstplayer2: the last lines, stop watchdog: {\"PLAYBACK_STOP\":{\"sts\":-1, \"stop_hang\":1}}\n");
    _exit(GP2_EXIT_ERROR);
}

static void StopWatchdogArm(void)
{
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = StopWatchdogFired;
    sigemptyset(&sa.sa_mask);
    sigaction(SIGALRM, &sa, NULL);
    alarm(g_stop_opening ? 1 : 8);
}

/* the last length sent unasked (0: none, live); -1: none sent yet */
int backend_last_length(double *length)
{
    if (g_ps.length_sent < 0)
    {
        return -1;
    }
    *length = g_ps.length_sent;
    return 0;
}

/* the stream has prerolled once (PLAYBACK_OPEN sts 0 was sent) */
gboolean backend_is_opened(void)
{
    return g_open_sent;
}

/* q / stdin closed before the stream opened: exteplayer3 cancels its open
 * thread and exits with 11 at once; here the pipeline gets 1 s to go to NULL
 * (the devices are freed cleanly), then the process ends with 11 */
int backend_stop_opening(void)
{
    g_stop_opening = 1;
    return backend_stop();
}

int backend_stop(void)
{
    int ret = 0;
    dvbSinksForget();
    if (g_gstIFDSrc)
    {
        g_iptv_download_timeout = 0;
        g_object_set(G_OBJECT(g_gstIFDSrc), "timeout", g_iptv_download_timeout, NULL);
        gst_clear_object(&g_gstIFDSrc);
    }
    if(g_gst_playbin)
    {
        GstState st = GST_STATE_NULL;
        GstStateChangeReturn res;
        /* a sink that hangs in the state change kept /dev/dvb busy for the
         * next player and for enigma2 (OpenViX stops with a watchdog too):
         * after 8 s the process ends, the kernel frees the devices */
        StopWatchdogArm();
        gst_element_set_state(g_gst_playbin, GST_STATE_NULL);
        res = gst_element_get_state(g_gst_playbin, &st, 0, 5 * GST_SECOND);
        alarm(0);
        /* the state change had 5 s */
        if(GST_STATE_CHANGE_SUCCESS == res
           && GST_STATE_NULL == st)
        {
            gst_object_unref(GST_OBJECT(g_gst_playbin));
            g_gst_playbin = NULL;
            /* the references to its sinks, pads and http source; only
             * now: no streaming thread runs a probe any more */
            CcDetach();
            brDetach();
            liveReset();
        }
        else
        {
            ret = -1;
        }

    }

    if (g_fileFd >= 0)
    {
        close(g_fileFd);
        g_fileFd = -1;
    }
    dashReset();

    memset(&g_playback_info, 0, sizeof(g_playback_info));
    InfoStructChanged();
    return ret;
}

int backend_pause(void)
{
    int sts = 0;
    /* "p" while winding: back to a normal segment where the picture is (the
     * trick mode one without audio stayed after "c", which saw no winding) */
    windStop(TRUE);
    if (g_playback_info.isReady)
    {
        if (GST_STATE_CHANGE_FAILURE == gst_element_set_state(g_gst_playbin, GST_STATE_PAUSED))
        {
            sts = -1;
        }
    }
    if (sts == 0)
    {
        g_playback_info.isPaused = 1;
        g_ps.user_paused = TRUE;
        g_ps.buffer_paused = FALSE;
        g_ps.pause_check_since = getTimestamp();
        if (0 == g_ps.paused_at && g_playback_info.isReady)
        {
            g_ps.paused_at = g_ps.pause_check_since;
        }
    }
    return sts;
}

/*
 * A source that is not a file or souphttpsrc (rtmp, ifdsrc, ...) may have
 * timed out during a long pause: servicemp3 of openATV does a "seeking
 * unpause" for everything but filesrc / souphttpsrc / its DASH pipeline.
 * Only playbin / playbin3 (the "source" property), a stream with a length
 * that answers the seeking query with seekable.
 */
static gboolean resumeNeedsSeek(void)
{
    g_autoptr(GstElement) src = NULL;
    gboolean ret = FALSE;

    if (!g_gst_playbin || g_ps.seek_busy || g_last_pos_ms < 0 || noLength() ||
        !g_object_class_find_property(G_OBJECT_GET_CLASS(g_gst_playbin), "source"))
    {
        return FALSE;
    }
    g_object_get(G_OBJECT(g_gst_playbin), "source", &src, NULL);
    if (src)
    {
        GstElementFactory *factory = gst_element_get_factory(src);
        const gchar *name = factory ? gst_plugin_feature_get_name(GST_PLUGIN_FEATURE(factory)) : NULL;
        if (name && strcmp(name, "filesrc") && strcmp(name, "souphttpsrc"))
        {
            g_autoptr(GstQuery) query = gst_query_new_seeking(GST_FORMAT_TIME);
            gboolean seekable = FALSE;
            if (gst_element_query(g_gst_playbin, query))
            {
                gst_query_parse_seeking(query, NULL, &seekable, NULL, NULL);
            }
            ret = seekable;
        }
    }
    return ret;
}

/*
 * A pause that did not take effect after 3 s (still PLAYING, PAUSED
 * pending): the pipeline hangs on the audio track - selected again and a
 * flush seek to where it is, then it pauses (servicemp3 does the same).
 */
static void pauseCheck(void)
{
    GstState st = GST_STATE_NULL, pending = GST_STATE_VOID_PENDING;
    if (0 == g_ps.pause_check_since || getTimestamp() - g_ps.pause_check_since < 3000)
    {
        return;
    }
    g_ps.pause_check_since = 0;
    if (!g_ps.user_paused || !isPlaybin())
    {
        return;
    }
    gst_element_get_state(g_gst_playbin, &st, &pending, 0);
    if (GST_STATE_PLAYING == st && GST_STATE_PAUSED == pending)
    {
        fprintf(stderr, "{\"GST_WARNING\":{\"msg\":\"pause did not take effect, audio selected again\"}}\n");
        if (g_audio_num > 0 && g_audio_idx >= 0)
        {
            SelectAudioStream(g_audio_idx);
        }
        if (g_last_pos_ms >= 0)
        {
            seekTracked(g_last_pos_ms * GST_MSECOND, 0);
        }
    }
}

int backend_resume(void)
{
    int sts = 0;
    /* how long the user's pause lasted, 0 = no pause */
    gint64 pausedMs = g_ps.paused_at ? getTimestamp() - g_ps.paused_at : 0;
    g_ps.paused_at = 0;
    if (g_playback_info.isReady)
    {
        if(g_playback_info.isForwarding || g_playback_info.BackWard || g_ps.wind_speed ||
           g_playback_info.SlowMotion || g_ps.rate_set)
        {
            backend_set_speed(1.0);
        }

        if (g_ps.buffering && !noLength() && (0 == g_playback_info.BufferingPercent || g_ps.buffer_paused))
        {
            /* the buffer is empty, or the buffering paused it and it is still
             * filling (E2iPlayer sends "c" before every seek and track
             * switch): it plays on at 100 % */
            g_ps.user_paused = FALSE;
            g_ps.buffer_paused = TRUE;
            return 0;
        }
        if (GST_STATE_CHANGE_FAILURE == gst_element_set_state(g_gst_playbin, GST_STATE_PLAYING))
        {
            sts = -1;
        }
        else if (pausedMs > 30000 && resumeNeedsSeek())
        {
            /* the "seeking unpause" of servicemp3: the source reads again
             * from the last position */
            fprintf(stderr, "{\"GST_WARNING\":{\"msg\":\"resume after %lld s pause, seek to the last position\"}}\n",
                    (long long)(pausedMs / 1000));
            seekTracked(g_last_pos_ms * GST_MSECOND, 0);
        }
    }

    if (sts == 0)
    {
        g_playback_info.isPaused = 0;
        g_ps.user_paused = FALSE;
    }
    return sts;
}

/* the current caps of a dvb sink's sink pad, NULL without */
static GstCaps *dvbSinkCaps(GstElement *sink)
{
    g_autoptr(GstPad) pad = sink ? gst_element_get_static_pad(sink, "sink") : NULL;
    return pad ? gst_pad_get_current_caps(pad) : NULL;
}

/*
 * AAC without a picture on the dvb audio sink: the box's AAC decoder (stereo)
 * stops after a flush seek - its time stands at what it decoded ahead
 * (14 s + 6.7 s), no sound, the stand-still ended the file. A fresh start
 * at the position plays (--start), so the seek goes through READY.
 */
static gboolean audioOnlyAac(void)
{
    g_autoptr(GstCaps) acaps = dvbSinkCaps(g_dvbAudioSink);
    g_autoptr(GstCaps) vcaps = dvbSinkCaps(g_dvbVideoSink);
    const GstStructure *s = (acaps && !gst_caps_is_empty(acaps)) ? gst_caps_get_structure(acaps, 0) : NULL;
    gint version = 0;
    if (!s || (vcaps && !gst_caps_is_empty(vcaps)) || !gst_structure_has_name(s, "audio/mpeg") ||
        !gst_structure_get_int(s, "mpegversion", &version))
    {
        return FALSE;
    }
    return (2 == version || 4 == version) ? TRUE : FALSE;
}

/* the flush seek itself; trick: keyframe seek of fast forward / rewind */
static gboolean doSeek(gint64 time_nanoseconds, const int after, const gboolean trick)
{
    GstSeekFlags flags = g_seek_flags;
    gboolean result = FALSE;
    gint gen = 0;

    if (rangeRefused())
    {
        return FALSE;
    }
    if (SEEK_SNAP_NEAREST == after)
    {
        /* the keyframe / segment start nearest to the position */
        flags = (GstSeekFlags)(flags | GST_SEEK_FLAG_SNAP_NEAREST);
    }
    else if (after)
    {
        /* the keyframe at or after the position (exteplayer3 "ga") */
        flags = (GstSeekFlags)(flags | GST_SEEK_FLAG_SNAP_AFTER);
    }
    if (trick)
    {
        flags = (GstSeekFlags)(flags | GST_SEEK_FLAG_KEY_UNIT | GST_SEEK_FLAG_TRICKMODE |
                               GST_SEEK_FLAG_TRICKMODE_NO_AUDIO);
    }
    if (time_nanoseconds < 0)
    {
        time_nanoseconds = 0;
    }
    if (!trick && !g_reseeking && !isDashPipeline() &&
        ((g_is_local_file && isPlaybin() && g_atomic_int_get(&g_ts_demux_eos)) || audioOnlyAac()))
    {
        g_atomic_int_set(&g_ts_demux_eos, 0);
        g_ts_reseek_sec = time_nanoseconds / (double)GST_SECOND;
        g_ts_reseek_after = after;
        g_ts_reseek_audio = -1;
        if (isPlaybin())
        {
            g_object_get(G_OBJECT(g_gst_playbin), "current-audio", &g_ts_reseek_audio, NULL);
        }
        gst_element_set_state(g_gst_playbin, GST_STATE_READY);
        /* in READY no streaming thread posts any more: an EOS from here
         * on is of the new start */
        gen = g_atomic_int_add(&g_seek_gen, 1) + 1;
        result = (GST_STATE_CHANGE_FAILURE != gst_element_set_state(g_gst_playbin, GST_STATE_PAUSED));
        if (!result)
        {
            g_ts_reseek_sec = -1.0;
        }
    }
    else
    {
        g_autoptr(GstElement) demux = NULL;
        /* before the seek goes out: an EOS posted from here on may already
         * be the one of the new data */
        gen = g_atomic_int_add(&g_seek_gen, 1) + 1;
        demux = (isDashPipeline() && DrmMpdWebm())
                    ? gst_bin_get_by_name(GST_BIN(g_gst_playbin), "d") : NULL;
        if (demux)
        {
            /* WebM DASH: matroskademux in push mode has no index and does
             * not pass the seek on ("no seek in push mode") - to dashdemux
             * itself, it flushes the demuxers behind it */
            result = gst_element_send_event(demux, gst_event_new_seek(1.0, GST_FORMAT_TIME, flags,
                                                                      GST_SEEK_TYPE_SET, time_nanoseconds,
                                                                      GST_SEEK_TYPE_NONE, GST_CLOCK_TIME_NONE));
        }
        else
        {
            result = gst_element_seek(g_gst_playbin, 1.0, GST_FORMAT_TIME, flags,
                                      GST_SEEK_TYPE_SET, time_nanoseconds,
                                      GST_SEEK_TYPE_NONE, GST_CLOCK_TIME_NONE);
        }
    }

    memset(&g_eos_fix, 0, sizeof(g_eos_fix));
    if (result)
    {
        /* an EOS stamped before this seek is of the flushed data */
        g_eos_accept_from = gen;
        /* the flush takes the sinks out of EOS: a new one comes at the end */
        g_ps.eos_wait.active = FALSE;
        g_last_pos_ms = GST_TIME_AS_MSECONDS(time_nanoseconds);
        g_ps.seek_target_ms = g_last_pos_ms;
        g_ps.pb3_offset_ms = 0;
        g_ps.seek_target_pending = TRUE;
        g_ps.seek_busy = TRUE;
        g_seek_busy_since = getTimestamp();
        /* the seek is at rate 1.0: a slow motion rate is gone */
        g_ps.rate_set = FALSE;
    }
    return result;
}

/* the last flush seek prerolled (ASYNC_DONE) or took too long: the newest
 * seek that waited for it */
static void seekDone(void)
{
    g_ps.seek_busy = FALSE;
    if (g_ps.seek_pending_sec >= 0)
    {
        double sec = g_ps.seek_pending_sec;
        g_ps.seek_pending_sec = -1.0;
        doSeek((gint64)(sec * GST_SECOND), g_seek_pending_after, FALSE);
    }
}

/*
 * A flush seek that is not a trick seek: one at a time. While the last one
 * has not prerolled yet only the newest target is kept (seekDone sends it);
 * while the TS seek through READY prerolls it takes that one's place (the
 * ASYNC_DONE of that preroll seeks there). TRUE: sent or waiting.
 */
static gboolean seekTracked(gint64 time_nanoseconds, const int after)
{
    if (time_nanoseconds < 0)
    {
        time_nanoseconds = 0;
    }
    if (g_ts_reseek_sec >= 0)
    {
        g_ts_reseek_sec = time_nanoseconds / (double)GST_SECOND;
        g_ts_reseek_after = after;
        g_ps.seek_pending_sec = -1.0;
        g_last_pos_ms = GST_TIME_AS_MSECONDS(time_nanoseconds);
        return TRUE;
    }
    if (g_ps.seek_busy && getTimestamp() - g_seek_busy_since < SEEK_BUSY_MAX_MS)
    {
        g_ps.seek_pending_sec = time_nanoseconds / (double)GST_SECOND;
        g_seek_pending_after = after;
        g_last_pos_ms = GST_TIME_AS_MSECONDS(time_nanoseconds);
        return TRUE;
    }
    g_ps.seek_pending_sec = -1.0;
    return doSeek(time_nanoseconds, after, FALSE);
}

static void windStop(const gboolean seekBack)
{
    if (0 == g_ps.wind_speed)
    {
        return;
    }
    g_ps.wind_speed = 0;
    g_ps.seek_pending_sec = -1.0;
    if (seekBack)
    {
        /* normal play from where the picture is (with audio again); after
         * the trick seek that may still be busy, not beside it */
        seekTracked(g_wind_target_ms * GST_MSECOND, 0);
    }
    ChangeSpeed(TRUE, 1.0);
}

int backend_seek_absolute_snap(const double seconds, const int after)
{
    gint64 time_nanoseconds = (gint64)(seconds * GST_SECOND);

    windStop(FALSE);
    if (time_nanoseconds < 0)
    {
        time_nanoseconds = 0;
    }
    if (!g_playback_info.isReady)
    {
        /* before the preroll: taken like --start once it plays (dropped for
         * a live stream). 0 too: it replaces a --start or the position a
         * restart (recoverTick) would go on from */
        g_start_sec = time_nanoseconds > 0 ? seconds : 0.0;
        g_last_pos_ms = time_nanoseconds > 0 ? GST_TIME_AS_MSECONDS(time_nanoseconds) : -1;
        return 0;
    }
    return ChangeSpeed(seekTracked(time_nanoseconds, after), 1.0);
}

int backend_seek_absolute(const double seconds)
{
    return backend_seek_absolute_snap(seconds, 0);
}

int backend_set_start(const double seconds)
{
    g_start_sec = seconds > 0 ? seconds : 0.0;
    return 0;
}

void backend_set_audio_uri(const char *uri)
{
    g_free(g_audio_uri);
    g_audio_uri = (uri && *uri) ? g_strdup(uri) : NULL;
}

int backend_set_speed(const float speed)
{
    if ((speed > 1.0f || speed < 0.0f) && g_playback_info.isReady)
    {
        /* fast forward (f<N>) / rewind (b<N>): a keyframe seek every 400 ms
         * to start + speed x elapsed time (windTick) - a rate change does
         * not work on the dvb sinks and rewind cannot work without a stop
         * position. Not for a stream without a length (live). */
        int64_t pos = 0;
        if (noLength() || rangeRefused())
        {
            return -1;
        }
        if (0 != backend_query_position(&pos))
        {
            pos = g_last_pos_ms > 0 ? g_last_pos_ms : 0;
        }
        if (0 == g_ps.wind_speed)
        {
            g_wind_start_ms = pos;
            g_wind_target_ms = pos;
        }
        else
        {
            /* a new speed goes on from where the last one got */
            g_wind_start_ms = g_wind_target_ms;
        }
        g_ps.wind_speed = (int)speed;
        g_wind_t0 = getTimestamp();
        g_wind_last_tick = 0;
        if (g_ps.user_paused)
        {
            gst_element_set_state(g_gst_playbin, GST_STATE_PLAYING);
            g_ps.user_paused = FALSE;
            g_playback_info.isPaused = 0;
        }
        return ChangeSpeed(TRUE, speed);
    }
    if (g_ps.wind_speed && (1.0f == speed || 0.0f == speed))
    {
        windStop(TRUE);
        return 0;
    }
    if (1.0f == speed)
    {
        int64_t pos = 0;
        if (!g_ps.rate_set)
        {
            /* no rate to undo: no seek (an untracked flush seek on top of
             * a busy one could deadlock) */
            return ChangeSpeed(TRUE, speed);
        }
        /* the end of slow motion: a flush seek at rate 1.0 where it is,
         * one at a time like every other */
        if (0 != backend_query_position(&pos))
        {
            pos = g_last_pos_ms > 0 ? g_last_pos_ms : 0;
        }
        return ChangeSpeed(seekTracked(pos * GST_MSECOND, 0), speed);
    }
    if (speed > 0.0f && speed < 1.0f && rangeRefused())
    {
        /* its end needs a seek the server cannot do */
        return -1;
    }

    gboolean result = gst_element_seek( g_gst_playbin, speed,
                                        GST_FORMAT_TIME,
                                        GST_SEEK_FLAG_NONE,
                                        GST_SEEK_TYPE_NONE, 0,
                                        GST_SEEK_TYPE_NONE, GST_CLOCK_TIME_NONE );
    if (result)
    {
        g_ps.rate_set = TRUE;
    }
    return ChangeSpeed(result, speed);
}

static void windTick(void)
{
    gint64 now = getTimestamp();
    gint64 target = 0;
    gint64 end_ms = 0;
    double length = 0.0;
    gboolean last = FALSE;

    if (0 == g_ps.wind_speed || g_ps.seek_busy || now - g_wind_last_tick < 400)
    {
        return;
    }
    g_wind_last_tick = now;
    target = g_wind_start_ms + (gint64)g_ps.wind_speed * (now - g_wind_t0);
    if (0 == backend_query_duration(&length) && length > 0)
    {
        end_ms = (gint64)(length * 1000) - 1000;
    }
    if (target <= 0)
    {
        /* rewind reached the start: plays from there */
        target = 0;
        last = TRUE;
    }
    else if (end_ms > 0 && target >= end_ms)
    {
        /* never closer than 1 s to the end: plays the rest */
        target = end_ms;
        last = TRUE;
    }
    g_wind_target_ms = target;
    if (last)
    {
        /* as exteplayer3: the front end leaves its trick mode (ServiceApp:
         * evSOF / evEOF), the stream plays on from there */
        fprintf(stderr, "{\"PLAYBACK_TRICK_END\":{\"dir\":%d}}\n", g_ps.wind_speed > 0 ? 1 : -1);
        windStop(TRUE);
        return;
    }
    /* forward: the keyframe at or after the target - the one before it was
     * the same keyframe again and again while the GOP is longer than the
     * step (a YouTube MP4 at f2: 1 s per tick, the picture ran at x1) */
    doSeek(target * GST_MSECOND, g_ps.wind_speed > 0 ? 1 : 0, TRUE);
}

/* the status line of the log: the position last reported, the decoder time
 * of the dvb sink, the pipeline position, the state; reads only, the
 * position rules keep their state */
void backend_log_status(char *buf, size_t size)
{
    gint64 pipeline = GST_CLOCK_TIME_NONE;
    gint64 decoder = GST_CLOCK_TIME_NONE;
    GstElement *sink = NULL;

    if (g_gst_playbin && !gst_element_query_position(g_gst_playbin, GST_FORMAT_TIME, &pipeline))
    {
        pipeline = GST_CLOCK_TIME_NONE;
    }
    if (g_dvbVideoSink || g_dvbAudioSink)
    {
        sink = GST_ELEMENT(gst_object_ref(g_dvbVideoSink ? g_dvbVideoSink : g_dvbAudioSink));
    }
    if (sink)
    {
        if (g_signal_lookup("get-decoder-time", G_OBJECT_TYPE(sink)))
        {
            g_signal_emit_by_name(sink, "get-decoder-time", &decoder);
        }
        gst_object_unref(sink);
    }
    snprintf(buf, size, "position %lld ms, decoder %lld ms, pipeline %lld ms, %s%s%s%s%s",
             (long long)g_last_pos_ms,
             (long long)(GST_CLOCK_TIME_IS_VALID(decoder) ? GST_TIME_AS_MSECONDS(decoder) : -1),
             (long long)(GST_CLOCK_TIME_IS_VALID(pipeline) ? GST_TIME_AS_MSECONDS(pipeline) : -1),
             isDashPipeline() ? "dash" : (isPlaybin3() ? "playbin3" : "playbin"),
             g_playback_info.isPaused ? ", paused" : "", g_ps.seek_busy ? ", seeking" : "",
             g_ps.buffering ? ", buffering" : "", g_ps.wind_speed ? ", winding" : "");
}

/* how long the main loop may wait for a command: shorter while winding */
int backend_poll_interval_ms(void)
{
    if (g_ps.wind_speed || g_ps.seek_busy)
    {
        return 100; /* the next keyframe seek, a seek that waits */
    }
    if (g_ps.eos_wait.active)
    {
        return 200; /* the end once the decoder stops */
    }
    if (g_ps.buffer_low_since && !g_ps.buffer_paused)
    {
        return 100; /* an empty buffer that may pause the stream */
    }
    /* closed captions: their pieces must reach the front end before the
     * picture does */
    return g_cc_enabled ? 250 : 1000;
}

/* the decoder time of a dvb sink that plays (video first, then audio; the
 * sinks of the DASH pipeline): GST_CLOCK_TIME_NONE when none gives one */
static gint64 sinkDecoderTime(void)
{
    GstElement *sinks[2] = { NULL, NULL };
    gint64 decoder_time = GST_CLOCK_TIME_NONE;
    int i;

    if (g_dvbVideoSink || g_dvbAudioSink)
    {
        sinks[0] = g_dvbVideoSink ? GST_ELEMENT(gst_object_ref(g_dvbVideoSink)) : NULL;
        sinks[1] = g_dvbAudioSink ? GST_ELEMENT(gst_object_ref(g_dvbAudioSink)) : NULL;
    }
    else if (isDashPipeline())
    {
        g_mutex_lock(&g_dash_lock);
        sinks[0] = g_dash.vsink ? GST_ELEMENT(gst_object_ref(g_dash.vsink)) : NULL;
        sinks[1] = g_dash.asink ? GST_ELEMENT(gst_object_ref(g_dash.asink)) : NULL;
        g_mutex_unlock(&g_dash_lock);
    }
    for (i = 0; i < 2; ++i)
    {
        if (!sinks[i])
        {
            continue;
        }
        if (!GST_CLOCK_TIME_IS_VALID(decoder_time) && g_signal_lookup("get-decoder-time", G_OBJECT_TYPE(sinks[i])))
        {
            gint64 t = GST_CLOCK_TIME_NONE;
            g_signal_emit_by_name(sinks[i], "get-decoder-time", &t);
            if (GST_CLOCK_TIME_IS_VALID(t) && t > 0)
            {
                decoder_time = t;
            }
        }
        gst_object_unref(sinks[i]);
    }
    return decoder_time;
}

/* EOS of the pipeline: TRUE when the decoder of a file with a length is
 * still more than 1.5 s before the end and its time is valid - playback
 * then goes on until the decoder time stands still (eosWaitTick) */
static gboolean eosWaitStart(void)
{
    gint64 duration = GST_CLOCK_TIME_NONE;
    gint64 decoder_time = GST_CLOCK_TIME_NONE;
    gint64 rest_ms = 0;

    g_ps.eos_wait.active = FALSE;
    if (!g_gst_playbin || !g_playback_info.isPlaying || !g_playback_info.isReady || g_ps.wind_speed ||
        !gst_element_query_duration(g_gst_playbin, GST_FORMAT_TIME, &duration) || duration <= 0)
    {
        return FALSE;
    }
    decoder_time = sinkDecoderTime();
    if (PosDebug())
    {
        /* why an EOS ends playback or waits for the decoder */
        fprintf(stderr, "{\"GST_WARNING\":{\"msg\":\"eos debug\",\"dec\":%lld,\"len\":%lld,\"vsink\":%d,\"asink\":%d,\"seek\":%d}}\n",
                (long long)(GST_CLOCK_TIME_IS_VALID(decoder_time) ? GST_TIME_AS_MSECONDS(decoder_time) : -1),
                (long long)GST_TIME_AS_MSECONDS(duration), g_dvbVideoSink ? 1 : 0, g_dvbAudioSink ? 1 : 0,
                (int)g_ps.seek_target_pending);
    }
    if (!GST_CLOCK_TIME_IS_VALID(decoder_time) || decoder_time >= duration)
    {
        return FALSE;
    }
    rest_ms = GST_TIME_AS_MSECONDS(duration - decoder_time);
    if (rest_ms < 1500)
    {
        return FALSE;
    }
    g_ps.eos_wait.active = TRUE;
    g_ps.eos_wait.since = getTimestamp();
    g_ps.eos_wait.moved_at = g_ps.eos_wait.since;
    g_ps.eos_wait.decoder_time = decoder_time;
    g_ps.eos_wait.max_wait = rest_ms + 5000;
    return TRUE;
}

/* after an early EOS: the end once the decoder time has not moved for 1 s
 * while playing, it reached the end, or the rest of the stream is long over */
static void eosWaitTick(void)
{
    GstState st = GST_STATE_NULL;
    gint64 now = 0;
    gint64 decoder_time = GST_CLOCK_TIME_NONE;
    gint64 duration = GST_CLOCK_TIME_NONE;
    gboolean end = FALSE;

    if (!g_ps.eos_wait.active)
    {
        return;
    }
    if (!g_gst_playbin || !g_playback_info.isPlaying)
    {
        g_ps.eos_wait.active = FALSE;
        return;
    }
    now = getTimestamp();
    if (GST_STATE_CHANGE_SUCCESS == gst_element_get_state(g_gst_playbin, &st, NULL, 0) && GST_STATE_PLAYING != st)
    {
        /* paused: standing still is right, the time counts from the resume */
        g_ps.eos_wait.moved_at = now;
        g_ps.eos_wait.since = now;
        return;
    }
    decoder_time = sinkDecoderTime();
    if (GST_CLOCK_TIME_IS_VALID(decoder_time) && decoder_time != g_ps.eos_wait.decoder_time)
    {
        g_ps.eos_wait.decoder_time = decoder_time;
        g_ps.eos_wait.moved_at = now;
    }
    if (now - g_ps.eos_wait.moved_at >= 1000 || now - g_ps.eos_wait.since >= g_ps.eos_wait.max_wait)
    {
        end = TRUE;
    }
    else if (GST_CLOCK_TIME_IS_VALID(decoder_time) &&
             gst_element_query_duration(g_gst_playbin, GST_FORMAT_TIME, &duration) && duration > 0 &&
             decoder_time + 200 * GST_MSECOND >= duration)
    {
        end = TRUE;
    }
    if (end)
    {
        g_ps.eos_wait.active = FALSE;
        g_playback_info.isPlaying = 0;
        InfoStructChanged();
    }
}

/*
 * DASH: a sink added from parsebin's pad-added (a streaming thread) while
 * the pipeline went to PLAYING can stay in PAUSED. The dvb sink shows the
 * picture anyway (its decoder starts in PAUSED), but it gives no decoder
 * time and the pipeline position stands at the end of the download - no
 * "j" answer, and the stand-still check ended a stream that played. A sink
 * that settled in PAUSED while the pipeline plays is set to PLAYING. Main
 * thread.
 */
static void dashSinksPlaying(void)
{
    GstElement *sinks[2] = { NULL, NULL };
    int k;
    if (!isDashPipeline())
    {
        return;
    }
    g_mutex_lock(&g_dash_lock);
    if (g_dash.vsink)
    {
        sinks[0] = GST_ELEMENT(gst_object_ref(g_dash.vsink));
    }
    if (g_dash.asink)
    {
        sinks[1] = GST_ELEMENT(gst_object_ref(g_dash.asink));
    }
    g_mutex_unlock(&g_dash_lock);
    for (k = 0; k < 2; ++k)
    {
        GstState cur = GST_STATE_VOID_PENDING;
        GstState pending = GST_STATE_VOID_PENDING;
        if (!sinks[k])
        {
            continue;
        }
        /* only a settled PAUSED, not one still prerolling (ASYNC) */
        if (GST_STATE_CHANGE_SUCCESS == gst_element_get_state(sinks[k], &cur, &pending, 0) && GST_STATE_PAUSED == cur)
        {
            fprintf(stderr, "{\"GST_WARNING\":{\"msg\":\"DASH: the %s sink stayed paused, set to playing\"}}\n",
                    k ? "audio" : "video");
            gst_element_set_state(sinks[k], GST_STATE_PLAYING);
        }
        gst_object_unref(sinks[k]);
    }
}

/* playbin3: the decoder time of a dvb sink is the buffer time it got; the
 * adaptive demuxers (hlsdemux2 / dashdemux2) put their segments 60 s further
 * (segment start 62 s for the first fragment of a VOD) - the stream time of
 * the sink's segment is the position. GST_CLOCK_TIME_NONE when it has none */
static gint64 SinkStreamTime(GstElement *sink, gint64 decoder_time)
{
    gint64 out = GST_CLOCK_TIME_NONE;
    g_autoptr(GstPad) pad = gst_element_get_static_pad(sink, "sink");
    GstEvent *event = pad ? gst_pad_get_sticky_event(pad, GST_EVENT_SEGMENT, 0) : NULL;
    if (event)
    {
        const GstSegment *segment = NULL;
        gst_event_parse_segment(event, &segment);
        if (segment && GST_FORMAT_TIME == segment->format)
        {
            /* also before the segment start: a seek lands on the keyframe
             * before the target, the decoder shows it first (start5_hls:
             * 60069 ms raw, start 65 s) - the stream time before the
             * target, at least 0 */
            guint64 t = GST_CLOCK_TIME_NONE;
            int sign = gst_segment_to_stream_time_full(segment, GST_FORMAT_TIME, (guint64)decoder_time, &t);
            if (sign > 0 && GST_CLOCK_TIME_IS_VALID(t))
            {
                out = (gint64)t;
            }
            else if (sign < 0)
            {
                out = 0;
            }
            if (PosDebug())
            {
                fprintf(stderr, "{\"GST_WARNING\":{\"msg\":\"segment debug\",\"raw\":%lld,\"start\":%lld,\"time\":%lld,\"base\":%lld,\"out\":%lld}}\n",
                        (long long)GST_TIME_AS_MSECONDS(decoder_time), (long long)GST_TIME_AS_MSECONDS(segment->start),
                        (long long)GST_TIME_AS_MSECONDS(segment->time), (long long)GST_TIME_AS_MSECONDS(segment->base),
                        (long long)(out >= 0 ? GST_TIME_AS_MSECONDS(out) : -1));
            }
        }
        gst_event_unref(event);
    }
    return out;
}

int backend_query_position(int64_t *mseconds)
{
    gint64 pos_ms = -1;
    PosInputs in = { 0 };
    gboolean prerolled = FALSE;

    if(mseconds)
    {
        *mseconds = 0;
    }

    if (!g_gst_playbin || !g_playback_info.isPlaying)
    {
        return -1;
    }

    GstState st;
    GstStateChangeReturn res = gst_element_get_state(g_gst_playbin, &st, 0, 0);
    /* also while paused: kc / kf jump from there (the decoder keeps its time) */
    if(GST_STATE_CHANGE_SUCCESS == res
       && (GST_STATE_PLAYING == st || GST_STATE_PAUSED == st))
    {
        gint64 playbin_time = GST_CLOCK_TIME_NONE;
        if (GST_STATE_PLAYING == st && !g_ps.seek_busy)
        {
            dashSinksPlaying();
        }
        gint64 decoder_time = GST_CLOCK_TIME_NONE;
        gboolean from_sink  = FALSE;

        gboolean result = gst_element_query_position(g_gst_playbin, GST_FORMAT_TIME, &playbin_time);
        if(!result)
        {
            playbin_time = 0;
        }
        GstElement *timeSink = NULL;
        if (isDashPipeline())
        {
            /* DASH pipeline: its sinks come after the state change that finds
             * the playbin ones, and they run unsynced - the pipeline position
             * is how far the data got (the whole file from a fast server),
             * only the decoder knows what is shown. Its own video sink first:
             * that state change may have found the audio sink alone (the
             * video sink came a moment later), and the audio sink gave no
             * time - no position in about every second start on the box */
            g_mutex_lock(&g_dash_lock);
            if (g_dash.vsink || g_dash.asink)
            {
                timeSink = GST_ELEMENT(gst_object_ref(g_dash.vsink ? g_dash.vsink : g_dash.asink));
            }
            g_mutex_unlock(&g_dash_lock);
            if (timeSink && !g_signal_lookup("get-decoder-time", G_OBJECT_TYPE(timeSink)))
            {
                gst_object_unref(timeSink);
                timeSink = NULL;
            }
        }
        if (!timeSink && (g_dvbAudioSink || g_dvbVideoSink))
        {
            timeSink = GST_ELEMENT(gst_object_ref(g_dvbVideoSink ? g_dvbVideoSink : g_dvbAudioSink));
        }
        if (timeSink)
        {
            from_sink = TRUE;
            g_signal_emit_by_name(timeSink, "get-decoder-time", &decoder_time);
            if (isPlaybin3() && GST_CLOCK_TIME_IS_VALID(decoder_time))
            {
                gint64 streamTime = SinkStreamTime(timeSink, decoder_time);
                if (GST_CLOCK_TIME_IS_VALID(streamTime))
                {
                    decoder_time = streamTime;
                }
            }
            gst_object_unref(timeSink);
            /* EOS fix start */
            gint64 timestamp = getTimestamp();
            if(0 == g_eos_fix.check_timestamp) g_eos_fix.check_timestamp = timestamp;

            if (GST_STATE_PLAYING != st || (isDashPipeline() && !GST_CLOCK_TIME_IS_VALID(decoder_time)) ||
                (g_ps.buffering && !noLength()))
            {
                /* paused: standing still is right, the 10 s start again;
                 * DASH without a decoder time: its pipeline position is the
                 * download, which stands once all is there; a VOD whose
                 * buffer is filling (a slow server) is not stuck */
                g_eos_fix.check_timestamp = timestamp;
            }
            else if(decoder_time  == g_eos_fix.decoder_time &&
               playbin_time  == g_eos_fix.playbin_time )
            {
                if(10000 < (timestamp-g_eos_fix.check_timestamp) )
                {
                    /* say why playback ends: the stream did not end, the
                     * position stood still for 10 s while playing */
                    fprintf(stderr, "{\"PLAYBACK_STOP\":{\"sts\":0, \"eos_fix\":1, \"ms\":%lld}}\n",
                            (long long)GST_TIME_AS_MSECONDS(GST_CLOCK_TIME_IS_VALID(decoder_time) ? decoder_time : playbin_time));
                    /* the main loop ends and stops it: a stop here left the
                     * callers (ASYNC_DONE, k, a speed change) with no
                     * pipeline */
                    g_playback_info.isPlaying = 0;
                    InfoStructChanged();
                    g_eos_fix.check_timestamp = timestamp;
                }
            }
            else
            {
                g_eos_fix.check_timestamp = timestamp;
                g_eos_fix.decoder_time    = decoder_time;
                g_eos_fix.playbin_time    = playbin_time;
            }
            /* EOS fix end */
        }
        else
        {
            decoder_time = playbin_time;
        }

        if (PosDebug())
        {
            /* where a position comes from (or why none does) */
            fprintf(stderr, "{\"GST_WARNING\":{\"msg\":\"position debug\",\"st\":%d,\"dec\":%lld,\"pb\":%lld,\"last\":%lld,\"synced\":%d,\"target\":%d,\"hls\":%d,\"played\":%lld,\"cand\":%lld,\"off\":%lld,\"done\":%d}}\n",
                    (int)st, (long long)(GST_CLOCK_TIME_IS_VALID(decoder_time) ? GST_TIME_AS_MSECONDS(decoder_time) : -1),
                    (long long)(result ? GST_TIME_AS_MSECONDS(playbin_time) : -1), (long long)g_last_pos_ms,
                    (int)g_ps.dec_synced, (int)g_ps.seek_target_pending, (int)g_ps.hls,
                    (long long)(g_ps.first_play_at ? getTimestamp() - g_ps.first_play_at : -1),
                    (long long)g_ps.offset_cand_ms, (long long)g_ps.start_offset_ms, (int)g_ps.offset_done);
        }

        prerolled = TRUE;
        in.playing = (GST_STATE_PLAYING == st);
        in.has_pipeline = result;
        in.pipeline_ns = playbin_time;
        in.from_sink = from_sink;
        in.decoder_ns = GST_CLOCK_TIME_IS_VALID(decoder_time) ? decoder_time : POS_NONE;
    }
    {
        /* the rules: position.c */
        PosState ps = {
            .last_pos_ms = g_last_pos_ms,
            .seek_target_pending = g_ps.seek_target_pending,
            .seek_target_ms = g_ps.seek_target_ms,
            .seek_started_ms = g_seek_busy_since,
            .pb3_offset_ms = g_ps.pb3_offset_ms,
            .dec_synced = g_ps.dec_synced,
            .dec_wait_since_us = g_ps.dec_wait_since,
            .first_play_at_ms = g_ps.first_play_at,
            .start_offset_ms = g_ps.start_offset_ms,
            .offset_cand_ms = g_ps.offset_cand_ms,
            .offset_cand_at_ms = g_ps.offset_cand_at,
            .offset_done = g_ps.offset_done,
        };
        in.prerolled = prerolled;
        in.dash_pipeline = isDashPipeline();
        in.playbin3 = isPlaybin3();
        in.hls = !in.dash_pipeline && isHlsUri();
        in.seek_busy = g_ps.seek_busy;
        in.ready = g_playback_info.isReady ? TRUE : FALSE;
        in.live = in.ready && noLength();
        in.now_us = g_get_monotonic_time();
        pos_ms = computePosition(&in, &ps);
        g_last_pos_ms = ps.last_pos_ms;
        g_ps.seek_target_pending = ps.seek_target_pending;
        g_ps.pb3_offset_ms = ps.pb3_offset_ms;
        g_ps.dec_synced = ps.dec_synced;
        g_ps.dec_wait_since = ps.dec_wait_since_us;
        g_ps.start_offset_ms = ps.start_offset_ms;
        g_ps.offset_cand_ms = ps.offset_cand_ms;
        g_ps.offset_cand_at = ps.offset_cand_at_ms;
        if (ps.offset_done && !g_ps.offset_done && ps.start_offset_ms)
        {
            LogDiag("position: the time stamps of the stream start at %lld ms, counted from there",
                    (long long)ps.start_offset_ms);
        }
        g_ps.offset_done = ps.offset_done;
    }
    if (pos_ms < 0)
    {
        return -1;
    }
    if(mseconds)
    {
        *mseconds = pos_ms;
    }
    else
    {
        fprintf(stderr, "{\"J\":{\"ms\":%lld}}\n", (long long)pos_ms);
    }
    return 0;
}

int backend_query_duration(double *length)
{
    double tmpLength = 0;
    gint64 duration = GST_CLOCK_TIME_NONE;
    gboolean result;

    if (!g_gst_playbin)
    {
        if (length)
        {
            *length = 0;
        }
        return -1;
    }
    result = gst_element_query_duration (g_gst_playbin, GST_FORMAT_TIME, &duration);
    if (!result)
    {
        if(length)
        {
            *length = 0;
        }
        return -1;
    }
    g_duration = duration;
    /* a live stream answers -1 (GST_CLOCK_TIME_NONE): length 0, not -0.0
     * (that stayed below length_sent's "nothing sent" and went out with
     * every DURATION message of a live DASH) */
    tmpLength = duration > 0 ? duration / ((double) GST_SECOND) : 0.0;
    if(!length)
    {
        /* unasked only when it changed: a live HLS posts a DURATION message
         * per playlist reload, 108 equal lines in 3.5 s for E2iPlayer to
         * parse ("l" still answers every time) */
        if (g_ps.length_sent < 0 || tmpLength > g_ps.length_sent + 0.5 || tmpLength < g_ps.length_sent - 0.5)
        {
            fprintf(stderr, "{\"PLAYBACK_LENGTH\":{\"length\":%lf, \"sts\":0}}\n", tmpLength);
            g_ps.length_sent = tmpLength;
        }
    }
    else
    {
        *length = tmpLength;
    }
    return 0;
}

/*
 * linux/dvb/video.h is not in the sysroot: the two ioctls of
 * blankPrimaryVideoDecoder (_IO from sys/ioctl.h, the direction bits differ
 * per architecture)
 */
#ifndef VIDEO_STOP
#define VIDEO_STOP          _IO('o', 21)
#endif
#ifndef VIDEO_SELECT_SOURCE
#define VIDEO_SELECT_SOURCE _IO('o', 23)
#endif
#define VIDEO_SOURCE_DEMUX  0

/* the last picture stays on the video plane after the player: OpenViX blanks
 * it after stopping servicemp3 (eTSMPEGDecoder::blankPrimaryVideoDecoder).
 * Skipped when the device is busy (enigma2 uses it) or with
 * GSTPLAYER2_NO_BLANK=1; errors are ignored. */
static void VideoBlank(void)
{
    const char *env = getenv("GSTPLAYER2_NO_BLANK");
    int fd;
    if (env && 0 == strcmp(env, "1"))
    {
        return;
    }
    fd = open("/dev/dvb/adapter0/video0", O_RDWR | O_NONBLOCK);
    if (fd < 0)
    {
        return;
    }
    (void)ioctl(fd, VIDEO_STOP, 1);
    (void)ioctl(fd, VIDEO_SELECT_SOURCE, VIDEO_SOURCE_DEMUX);
    close(fd);
}

int backend_deinit(void)
{
    backend_stop();
    /* the playlist proxy: its client threads stop fetching */
    DrmProxyStop();
    if (g_gst_playbin)
    {
        /* the pipeline did not go to NULL: its streaming threads may still
         * post messages (the wake pipe) and hand subtitle buffers to gsub -
         * both stay, the process has to end with _exit */
        return -1;
    }
    g_atomic_int_set(&g_sfd, -1);
    /* the PNG files of the picture subtitles */
    GsubStop();
    /* only when the pipeline is gone: its video sink holds the device */
    VideoBlank();
    return 0;
}

int backend_set_download_timeout(const uint64_t mseconds)
{
    g_iptv_download_timeout = mseconds;
    if (NULL != g_gstIFDSrc)
    {
        g_object_set(G_OBJECT(g_gstIFDSrc), "timeout", g_iptv_download_timeout, NULL);
    }
    return 0;
}

int backend_set_dash_max_video(const int width, const int height)
{
    g_dash.maxWidth = width > 0 ? width : 0;
    g_dash.maxHeight = height > 0 ? height : 0;
    DrmSetMaxVideo((guint)g_dash.maxWidth, (guint)g_dash.maxHeight);
    return 0;
}

int backend_set_is_live(const gboolean live)
{
    g_is_live = live ? TRUE : FALSE;
    if (NULL != g_gstIFDSrc)
    {
        g_object_set(G_OBJECT(g_gstIFDSrc), "is_live", g_is_live, NULL);
    }
    return 0;
}
