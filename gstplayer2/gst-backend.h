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

#ifndef GST_BACKEND_H
#define GST_BACKEND_H

#include <stdint.h>
#include <gst/gst.h>
#include <gst/pbutils/missing-plugins.h>
#include <gst/pbutils/descriptions.h>

#define DUMP_BOOL(x) ((x) ? "true" : "false")

/* exit codes, as exteplayer3 (README: Exit codes) */
enum
{
    GP2_EXIT_OK = 0,
    GP2_EXIT_ERROR = 1,          /* usage, option value, stop watchdog, abort after the open */
    GP2_EXIT_OPEN_FAILED = 10,   /* the open failed, or an abort before it */
    GP2_EXIT_QUIT_OPENING = 11,  /* q / stdin closed while opening */
    GP2_EXIT_NO_PIPELINE = -10,  /* 246: no playbin (missing GStreamer plugins) */
    GP2_EXIT_CTRL_C = -1         /* 255: SIGINT */
};

typedef enum {
  GST_PLAY_FLAG_VIDEO         = (1 << 0),
  GST_PLAY_FLAG_AUDIO         = (1 << 1),
  GST_PLAY_FLAG_TEXT          = (1 << 2),
  GST_PLAY_FLAG_VIS           = (1 << 3),
  GST_PLAY_FLAG_SOFT_VOLUME   = (1 << 4),
  GST_PLAY_FLAG_NATIVE_AUDIO  = (1 << 5),
  GST_PLAY_FLAG_NATIVE_VIDEO  = (1 << 6),
  GST_PLAY_FLAG_DOWNLOAD      = (1 << 7),
  GST_PLAY_FLAG_BUFFERING     = (1 << 8),
  GST_PLAY_FLAG_DEINTERLACE   = (1 << 9)
} GstPlayFlags;

typedef struct PlaybackInfo_s
{
    unsigned char isReady;
    unsigned char isPlaying;
    unsigned char isPaused;
    unsigned char isForwarding;

    float BackWard;
    int   SlowMotion;
    int   Speed;
    int   AVSync;
    int   BufferingPercent;
} PlaybackInfo_t;

typedef struct StrPair_s
{
    char *pKey;
    char *pVal;
}StrPair_t;

typedef struct TrackDescription_s
{
    int                   Id;
    char *                Name;
    char *                Encoding;
    unsigned int          frame_rate;
    int                   width;
    int                   height;
    int                   progressive;
    /* the keys exteplayer3 v188 adds to a track (a: c d t sr br cl bps,
     * v: an ad hdr pr bd br dv cr tc, s: f t) as ",\"key\":value..." */
    char *                Extra;

} TrackDescription_t;

void backend_init(int *argc, char **argv[], const int sfd);
int  backend_add_key(const char *arg);
/* -1: the pipeline did not stop, its threads may still run - the wake pipe
 * must stay open, end the process with _exit */
int  backend_deinit(void);
int  backend_play(gchar *filename, gchar *download_buffer_path, guint64 ring_buffer_max_size, gint64 buffer_duration, gint buffer_size, StrPair_t **http_header_fields, gchar *video_sink_name, gchar *audio_sink_name, gboolean subtitles_enabled);
int  backend_stop(void);
int  backend_stop_opening(void);
gboolean backend_is_opened(void);
int  backend_seek_absolute(const double seconds);
/* after != 0: land on the first keyframe at or after the position */
int  backend_seek_absolute_snap(const double seconds, const int after);
/* --start: position the stream before it starts playing (not live streams) */
int  backend_set_start(const double seconds);
/* --playbin3: playbin3 instead of playbin and the own DASH pipeline */
int  backend_set_playbin3(const int enable);
/* -x <uri>: the sound from a separate stream (playbin's suburi), as
 * exteplayer3 -x; NULL: none */
void backend_set_audio_uri(const char *uri);
/* c_l: the chapter list (TOC) again */
void backend_send_chapters(void);
int  backend_set_speed(const float speed);
int  backend_poll_interval_ms(void);
/* the status line of the log (position, decoder and pipeline time, ...) */
void backend_log_status(char *buf, size_t size);
int  backend_pause(void);
int  backend_resume(void);
int  backend_query_position(int64_t *ms);
int  backend_query_duration(double *length);
/* the length last sent unasked (PLAYBACK_LENGTH); -1: none yet */
int  backend_last_length(double *length);
TrackDescription_t* backend_get_tracks_list(const char type, int *num);
TrackDescription_t* backend_get_current_track(const char type);
int backend_set_track(const char type, const int id);
/* the id of the n-th listed audio / subtitle track, -2 none */
int backend_track_id_at(const char type, const int pos);
/* -i: the n-th listed track, kept until the list is known */
int backend_set_track_at(const char type, const int pos);
/* 'i': the PLAYBACK_INFO line again */
void backend_send_playback_info(void);
const PlaybackInfo_t* backend_get_playback_info(void);
void backend_gst_poll(void);
int backend_set_download_timeout(const uint64_t mseconds);
int backend_set_is_live(const gboolean live);
/* DASH: limit the video representation (0 = no limit) */
int backend_set_dash_max_video(const int width, const int height);
/* -G <dir> [-W <w>x<h>]: picture subtitles as PNG files (exteplayer3 -G);
 * size NULL keeps 1280x720; -1 for a directory / size that is refused */
int backend_set_graphic_subtitles(const char *dir, const char *size);
/* returns a newly allocated copy of str escaped for a JSON string value (g_free it) */
gchar *json_escape(const gchar *str);

#endif /* GST_BACKEND_H */
