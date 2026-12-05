/* the position the player reports (J): the rules, without GStreamer - the
 * values the pipeline gives in, the position out (see position.c) */
#ifndef GSTPLAYER2_POSITION_H
#define GSTPLAYER2_POSITION_H

#include <glib.h>

/* nanoseconds as GStreamer counts them; POS_NONE = no time
 * (GST_CLOCK_TIME_NONE) */
#define POS_NONE ((gint64)-1)
#define POS_SECOND ((gint64)1000000000)
#define POS_MSECOND ((gint64)1000000)

typedef struct
{
    gboolean prerolled;      /* the pipeline is in PLAYING or PAUSED */
    gboolean playing;        /* PLAYING (else PAUSED) */
    gboolean has_pipeline;   /* the pipeline answered the position query */
    gint64 pipeline_ns;      /* its position (0 when it did not answer) */
    gboolean from_sink;      /* a dvb sink was asked for its decoder time */
    gint64 decoder_ns;       /* the decoder time, POS_NONE for none; without
                              * a sink the pipeline position */
    gboolean dash_pipeline;  /* the own DASH pipeline */
    gboolean playbin3;
    gboolean seek_busy;      /* a flush seek has not settled yet */
    gboolean ready;          /* the stream prerolled once */
    gboolean live;           /* no length (live HLS / DASH) */
    gint64 now_us;           /* g_get_monotonic_time() */
} PosInputs;

typedef struct
{
    gint64 last_pos_ms;          /* last position, or the target of a seek */
    gboolean seek_target_pending;
    gint64 seek_target_ms;       /* -1: this stream had no seek */
    gint64 seek_started_ms;      /* now_us / 1000 when the last seek began */
    gint64 pb3_offset_ms;        /* playbin3: decoder time -> position */
    gboolean dec_synced;         /* the decoder time came close to the pipeline's */
    gint64 dec_wait_since_us;    /* first PLAYING query while not synced, 0 none */
    gint64 first_play_at_ms;     /* first PLAYING of the stream, 0 none */
} PosState;

/* the position in ms, -1 for none; updates the state */
gint64 computePosition(const PosInputs *in, PosState *st);

#endif
