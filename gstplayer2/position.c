/*
 * The position the player reports (J), as rules on plain numbers: the
 * backend asks the pipeline and the dvb sink, this decides. Kept apart so a
 * host test (.github/ci/test_position.c) pins each rule with the case that
 * made it.
 */
#include "position.h"

static gint64 AbsDiff(gint64 a, gint64 b)
{
    return a > b ? a - b : b - a;
}

/*
 * HLS VOD with playbin: the dvb sink gives the time stamps of the stream,
 * which may start later than 0 (Apple bipbop_adv_example_hevc: 9.9 s at the
 * first picture, the segment starts at 0) - exteplayer3 and playbin3 count
 * from the start of the stream. In the first seconds of a stream without a
 * seek: a decoder time ahead of the time played by an amount that stays the
 * same for 1 s is the start offset; it holds for the whole stream (a seek
 * to 300 s lands at the time stamp 310 s). A time that is not ahead in the
 * first second: no offset. The decoder time without the offset.
 */
static gint64 HlsStartOffset(const PosInputs *in, PosState *st, gint64 dec_ms, gint64 now_ms)
{
    if (!st->offset_done && in->playing && st->seek_target_ms < 0 && st->first_play_at_ms)
    {
        gint64 played_ms = now_ms - st->first_play_at_ms;
        gint64 cand = dec_ms - played_ms;
        /* also while the length is not known yet (a VOD looks live for the
         * first moment: J 10036 slipped through then), but not the time of
         * a live stream (hours) */
        if (dec_ms > played_ms + 1500 && cand < 60000)
        {
            if (!st->offset_cand_at_ms || AbsDiff(cand, st->offset_cand_ms) > 1000)
            {
                st->offset_cand_ms = cand;
                st->offset_cand_at_ms = now_ms;
            }
            else if (!in->live && now_ms - st->offset_cand_at_ms >= 1000)
            {
                st->start_offset_ms = st->offset_cand_ms;
                st->offset_done = TRUE;
            }
        }
        else if (played_ms >= 1000 && dec_ms <= played_ms + 1500)
        {
            st->offset_done = TRUE;
        }
        if (played_ms >= 8000)
        {
            /* a live stream keeps its time; a VOD decided by now */
            st->offset_done = TRUE;
            if (in->live)
            {
                st->start_offset_ms = 0;
            }
        }
        if (!st->offset_done && st->offset_cand_at_ms)
        {
            /* while it is a candidate: from it, so the start is not 10 s */
            return MAX(dec_ms - st->offset_cand_ms, 0);
        }
    }
    return MAX(dec_ms - st->start_offset_ms, 0);
}

gint64 computePosition(const PosInputs *in, PosState *st)
{
    gint64 pos_ms = -1;
    const gint64 now_ms = in->now_us / 1000;

    if (in->prerolled && in->has_pipeline)
    {
        const gint64 decoder = in->decoder_ns;
        const gint64 pipeline = in->pipeline_ns;
        if (POS_NONE != decoder && (decoder > 0 || pipeline < POS_SECOND))
        {
            /* validate time from decoder */
            gint64 diff = AbsDiff(decoder, pipeline);
            /* no playbin3 exception: in PLAYING its pipeline position is how
             * far the dvb sinks got the data, as with playbin (box,
             * POS_DEBUG: 61440 ms = the end of DASH tpl_num from the first
             * second while the decoder said 2.1 .. 8.2 s); also for the DASH
             * pipeline, whose position runs ahead by the download: it keeps
             * out the value a dvb sink gives before its first frame
             * (95442641 ms). Paused or still prerolling after a seek: the
             * decoder keeps the old time, the target is where it is */
            gboolean at_target = st->seek_target_pending && (!in->playing || in->seek_busy);
            gboolean stale = FALSE;
            if (!st->dec_synced)
            {
                if (in->playing && 0 == st->dec_wait_since_us)
                {
                    st->dec_wait_since_us = in->now_us;
                }
                if (decoder > pipeline + 2 * POS_SECOND &&
                    (0 == st->dec_wait_since_us || in->now_us - st->dec_wait_since_us < 5 * G_USEC_PER_SEC))
                {
                    /* ahead: still the time of the stream played before (HLS
                     * 62 s at the start of a 29 s stream) */
                    stale = TRUE;
                }
                else if (in->playing)
                {
                    st->dec_synced = TRUE;
                }
            }
            if (stale || (!in->playing && st->last_pos_ms < 0))
            {
                /* the preroll before it ever played: the decoder still has
                 * the time of the stream played before. The pipeline time
                 * only when it fits the time played so far (or a seek /
                 * --start goes there): in the preroll a text sink gives its
                 * first cue (MKV 9200 ms) and a live HLS its live time
                 * (7194 s), the decoder then said 89 ms */
                gint64 pb_ms = pipeline / POS_MSECOND;
                gint64 played_ms = st->dec_wait_since_us ? (in->now_us - st->dec_wait_since_us) / 1000 : 0;
                if (st->seek_target_pending || st->seek_target_ms >= 0)
                {
                    pos_ms = pb_ms;
                }
                else
                {
                    /* no more than the time played: the pipeline time is how
                     * far the data got into the sinks, 2000 .. 4680 ms in the
                     * first 0.2 s (stalestart_nob: J 1920 ms on a file
                     * from 0) */
                    pos_ms = (pb_ms <= played_ms + 2000) ? MIN(pb_ms, played_ms) : 0;
                }
            }
            /* far apart: wrong only when the decoder is ahead (the value a
             * dvb sink gives before its first frame); far behind is the
             * pipeline pulled away - the text sink of a live HLS with WebVTT
             * carries the live time (600 s vs 9 s), the position stood at
             * the first value */
            else if ((diff / POS_SECOND < 180 || decoder < pipeline) && !at_target)
            {
                gint64 dec_ms = decoder / POS_MSECOND;
                gint64 since_seek = now_ms - st->seek_started_ms;
                if (in->playbin3 && st->seek_target_pending && in->playing && st->seek_target_ms > 0 &&
                    dec_ms < st->seek_target_ms - 2000 && dec_ms <= since_seek + 2000)
                {
                    /* playbin3 (hlsdemux2 / dashdemux2): after a seek the
                     * decoder time starts again near 0 (gf 50 -> 4.6 s 5 s
                     * later): it counts from the seek target. Only a time
                     * that started again (small): a keyframe before the
                     * target is no restart */
                    st->pb3_offset_ms = st->seek_target_ms - dec_ms;
                }
                if (in->hls && !in->playbin3)
                {
                    dec_ms = HlsStartOffset(in, st, dec_ms, now_ms);
                }
                pos_ms = dec_ms + (in->playbin3 ? st->pb3_offset_ms : 0);
                {
                    /* the first 200 ms of a live HLS: the dvb sink gives the
                     * raw PTS (7192825 ms) until its segment comes, then
                     * 1064 ms - far ahead of the time played in the first
                     * 3 s, while this stream had no seek: 0 */
                    gint64 played_ms = st->first_play_at_ms ? now_ms - st->first_play_at_ms : 0;
                    /* before PLAYING only while no position came yet: a
                     * PLAYING that never comes must not hold it at 0 */
                    gboolean early = st->seek_target_ms < 0 && played_ms < 3000 &&
                                     (st->first_play_at_ms || st->last_pos_ms <= 0);
                    /* also before PLAYING (no first_play_at yet): ZDF live
                     * gave 10792952 ms 2.8 s after PLAYBACK_PLAY, then 96.
                     * A file from the start without a seek: a time more
                     * than 1.5 s ahead of the time played is the decoder
                     * PTS of the run before, below the pipeline time that
                     * shows how far the data got (timing_mp4_local: 2702,
                     * 6058, then 86 ms, all in the first 0.3 s). Only in
                     * the first second: a TS with a PTS wrap is ahead from
                     * the start (ts_wrap 4798 ms 2.9 s after PLAY) */
                    if (early && (pos_ms > played_ms + 10000 ||
                                  (!in->live && played_ms < 1000 && pos_ms > played_ms + 1500)))
                    {
                        pos_ms = 0;
                    }
                }
                /* no "target until the decoder got there": a TS seek that
                 * does not take place (tsdemux) looks the same as a decoder
                 * that still has the old time - it was reported as the
                 * target for 5 s, then jumped back */
                if (in->playing)
                {
                    st->seek_target_pending = FALSE;
                }
            }
        }
        else if (in->from_sink && !in->dash_pipeline && pipeline > 0)
        {
            /* the decoder gives no time (HiSilicon MP4, an audio decoder that
             * stays at 0): the pipeline position, as servicemp3. Not in the
             * first 3 s when it does not fit the time played: a live HLS
             * gives its live time (7192947 ms) before the decoder's first
             * time (1073 ms) */
            gint64 pb_ms = pipeline / POS_MSECOND;
            gint64 played_ms = st->first_play_at_ms ? now_ms - st->first_play_at_ms : 0;
            /* also when the decoder had a time before: playbin3 gives none
             * for a moment at the start, the pipeline then ramps with the
             * download (Apple TS 1044 .. 11000 ms in 0.5 s, timing_mp4_local
             * 6805 ms, then 90) */
            gboolean early = st->seek_target_ms < 0 && played_ms < 3000 &&
                             (st->first_play_at_ms || st->last_pos_ms <= 0);
            pos_ms = (early && pb_ms > played_ms + 2000) ? 0 : pb_ms;
        }
    }

    if (pos_ms >= 0 && in->live && st->last_pos_ms > pos_ms && st->last_pos_ms - pos_ms < 15000 &&
        !st->seek_target_pending && !in->seek_busy && now_ms - st->seek_started_ms > 5000)
    {
        /* a live stream without a seek does not go back: the playlist stood
         * still for 18 s (hlive_freeze), the decoder ran dry and came back
         * 1.3 s lower (42088 -> 40833 ms); it stays until the time is
         * there again */
        pos_ms = st->last_pos_ms;
    }
    if (pos_ms >= 0)
    {
        st->last_pos_ms = pos_ms;
    }
    else if (st->last_pos_ms >= 0 && in->ready)
    {
        /* paused, just seeked (the decoder still has the old time) or no
         * time for a moment: the last position or the seek target */
        pos_ms = st->last_pos_ms;
    }
    return pos_ms;
}
