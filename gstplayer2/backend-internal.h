/*
 * What gst-backend.c, tracks.c, closedcaptions.c, audioinfo.c, cencdec.c, cencmoov.c and gsub.c
 * share - nothing else of one file is visible to the others. Not for the
 * front end (gstplayer.c sees only gst-backend.h).
 */
#ifndef GSTPLAYER2_BACKEND_INTERNAL_H
#define GSTPLAYER2_BACKEND_INTERNAL_H

#include "gst-backend.h"
#include "log.h"

/* the oldest versions the code builds with: a clear message instead of
 * errors deep in the sources. Inside #ifdef: cppcheck runs without the
 * GStreamer / GLib headers and cannot evaluate the macros */
#ifdef GST_CHECK_VERSION
#if !GST_CHECK_VERSION(1, 16, 0)
#error "gstplayer2 needs GStreamer >= 1.16 (GstVideoCaptionMeta with its caption type)"
#endif
#endif
#ifdef GLIB_CHECK_VERSION
#if !GLIB_CHECK_VERSION(2, 44, 0)
#error "gstplayer2 needs GLib >= 2.44 (g_autoptr / g_autofree)"
#endif
#endif

/* the id exteplayer3 gives its closed caption track: front ends know it */
#define CC_TRACK_ID 65536

/* ---- gst-backend.c ---- */

/* DASH pipeline (createDashPlaybackPipeline): the demuxer's pads show up
 * from its streaming thread, so everything in it is guarded by g_dash_lock */
typedef struct
{
    GstElement *demux;
    GstElement *vsink;
    GstElement *asink;
    const gchar *vsinkFactory;
    const gchar *asinkFactory;
    GPtrArray  *audioPads;      /* dashdemux audio_* pads in the order they appear */
    gint        audioLinked;    /* index into audioPads of the played one, -1 none */
    gint        audioWanted;    /* -i, taken at the start: g_audio_idx follows the
                                 * linked set and changes while the pads show up */
    gboolean    videoLinked;
    gboolean    noMorePads;     /* every adaptation set has its pad */
    GstElement *aQueue;         /* the audio branch queue ! parsebin [! capsfilter] ! asink, */
    GstElement *aParse;         /* taken down for another audio set */
    GstElement *aFilter;
    gchar      *videoEncoding;
    gchar      *audioEncoding;
    gint        videoWidth;
    gint        videoHeight;
    guint       videoFrameRate; /* fps * 1000 like the playbin tracks */
    GstStructure *videoCaps;    /* the last caps of the video stream (v_c details) */
    GstStructure *audioCaps;    /* the caps of the played audio set (a_l details) */
    gint        maxWidth;       /* -M, 0 = no limit */
    gint        maxHeight;
} DashState_t;

extern GstElement *g_gst_playbin;
extern PlaybackInfo_t g_playback_info;
extern gint64 g_duration;
extern gint64 g_last_pos_ms;         /* last position, or the target of a seek */
extern GMutex g_dash_lock;
extern DashState_t g_dash;

gboolean isPlaybin(void);
gboolean isPlaybin3(void);
gboolean isDashPipeline(void);
/* DASH pipeline: play another audio adaptation set */
int dashSwitchAudio(int i);
/* the -H fields (and ssl-strict off) for an http source */
void gstApplyHttpHeaders(GstElement *element);

/* ---- tracks.c ---- */

extern TrackDescription_t *g_audio_tracks;
extern TrackDescription_t *g_video_tracks;
extern TrackDescription_t *g_subtitle_tracks;
extern int g_audio_num;
extern int g_video_num;
extern int g_subtitle_num;
extern int g_audio_idx;
extern int g_video_idx;
extern int g_subtitle_idx;

void TracksReset(void);
/* a local file: the forced flags of its MKV subtitle tracks (none: NULL) */
void TracksForcedFromFile(const char *path);
void TracksRefresh(void);
void TracksPoll(void);
void TracksStartRetries(void);
void TracksMarkDirty(void);
void TracksConnectPlaybin(GstElement *playbin);
void TracksApplyDeferred(void);
/* playbin audio stream i: switched on the next PLAYING (TracksApplyDeferred) */
void TracksDeferAudio(int i);
guint TracksFrameRate(const GstStructure *str);
void UpdateVideoTrackInf_1(const int aspect, const int width, const int height);
void UpdateVideoTrackInf_2(const unsigned int framerate);
void UpdateVideoTrackInf_3(const unsigned int progressive);
int SelectAudioStream(int i);
/* the dvb video sink's eventGammaChanged: the HDR type when caps and SEI
 * say nothing */
void TracksSetSinkGamma(int gamma);
/* subtitle sink: the text of a buffer for PLAYBACK_SUBTITLE (NULL: none),
 * the CEA-608 payload type of a caption stream (-1: not one) */
gchar *SubtitleText(const GstStructure *s, const guint8 *data, gsize size);
int SubtitleCcPayload(const GstStructure *s);
/* playbin3: the stream collection */
void Pb3Reset(void);
void Pb3TakeCollection(GstMessage *msg);
void Pb3TakeSelected(GstMessage *msg);

/* ---- closedcaptions.c ---- */

extern gboolean g_cc_enabled;
/* HDR seen in the HEVC SEI: 0 none, 1 HDR10, 2 HLG (atomic) */
extern gint g_bitstream_hdr;
/* Dolby Vision profile of the HEVC RPU NAL units: 0 none (atomic) */
extern gint g_bitstream_dv;

void CcAttach(GstElement *sink);
void CcDetach(void);
void CcReset(void);
void CcTick(void);
gboolean CcAvailable(void);
void CcEnable(const gboolean on);
/* a CEA-608 subtitle stream (MOV c608) is the selected track or not */
void CcStreamSelect(const gboolean on);
/* subtitle sink streaming thread: a buffer of that stream, ms stream time */
void CcStreamBuffer(const guint8 *data, gsize size, int payload, gint64 ms);

/* ---- gsub.c ---- */

/* -G given: picture subtitles as PNG files + s_a */
gboolean GsubEnabled(void);
/* subtitle sink streaming thread: a buffer of a PGS / DVB / DVD stream */
void GsubBuffer(GstPad *pad, const GstStructure *caps, GstBuffer *buffer, int trackId);
/* the "gsub" application message: its line to the front end */
void GsubBusMessage(const GstStructure *s);
/* the subtitle sink: s_f and a decoder reset on a flush */
void GsubAttachSink(GstElement *sink);
/* a subtitle pad of matroskademux: the DVD palette of its idx */
void GsubWatchDemuxPad(GstPad *pad);
void GsubSetVideoSize(int w, int h);
void GsubStop(void);

/* ---- audioinfo.c ---- */

void AudioInfoReset(void);
void AudioInfoWatch(GstPad *pad, int idx, const GstCaps *caps);
void AudioInfoGet(int idx, const char **desc, guint *channels, guint *rate, guint *bits);
gboolean AudioInfoPending(void);
guint AudioInfoAacChannels(const GstStructure *s);

/* ---- cencdec.c ---- */

gboolean CencAddKey(const char *arg);
gboolean CencRegister(void);
gboolean CencHaveKeys(void);

/* ---- cencmoov.c ---- */

/* the encryption of one sample of an MP4 without fragments */
typedef struct
{
    gboolean cbcs;
    guint crypt, skip;
    guint8 kid[16];
    guint8 iv[16];
    guint nsub;
    guint8 *subs;   /* nsub * 6 bytes (clear 16 bit, encrypted 32 bit), g_free */
} CencMoovSample_t;

void CencMoovWatch(GstElement *qtdemux);
gboolean CencMoovSample(const gchar *upstream, guint trackId, GstClockTime dts, gsize size, guint *hint,
                        CencMoovSample_t *out);

/* ---- drmprep.c ---- */

/* keys of the MPD / HLS playlists; the URI to play instead or NULL.
 * REDIRECTED: the URI is the playlist's redirect target (a restart goes
 * to the given one again) */
gchar *DrmPrepare(const gchar *uri, gboolean *redirected);
/* -x video + audio MP4 with an index: the URI of one MPD for both, or NULL */
gchar *DrmPairMpd(const gchar *video, const gchar *audio, gboolean *webm);
/* WebM video in the last MPD: no Representation switches */
gboolean DrmMpdWebm(void);
/* -M: the largest video a WebM MPD keeps (0: any) */
void DrmSetMaxVideo(guint width, guint height);
/* at the exit: the playlist proxy stops, its fetches end (0.5 s at most) */
void DrmProxyStop(void);

#endif
