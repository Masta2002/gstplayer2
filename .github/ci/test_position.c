/*
 * Host test of the position rules (gstplayer2/position.c): every rule with
 * the case on the box that made it. Only GLib is needed:
 *   cc -I gstplayer2 gstplayer2/position.c .github/ci/test_position.c \
 *      $(pkg-config --cflags --libs glib-2.0) -o test_position && ./test_position
 */
#include <stdio.h>
#include "position.h"

#define MS(x) ((gint64)(x) * POS_MSECOND)
#define NOW_US ((gint64)1000000000)   /* an arbitrary monotonic "now" */
#define NOW_MS (NOW_US / 1000)

static int g_failed = 0;

static void expect(const char *name, gint64 got, gint64 want)
{
    if (got == want)
    {
        printf("  [ok] %s: %lld\n", name, (long long)got);
    }
    else
    {
        printf("  [FAIL] %s: %lld, expected %lld\n", name, (long long)got, (long long)want);
        g_failed = 1;
    }
}

static PosInputs playing(gint64 decoder_ms, gint64 pipeline_ms)
{
    PosInputs in = { 0 };
    in.prerolled = TRUE;
    in.playing = TRUE;
    in.has_pipeline = TRUE;
    in.pipeline_ns = MS(pipeline_ms);
    in.from_sink = TRUE;
    in.decoder_ns = decoder_ms < 0 ? POS_NONE : MS(decoder_ms);
    in.ready = TRUE;
    in.now_us = NOW_US;
    return in;
}

static PosState fresh(void)
{
    PosState st = { 0 };
    st.last_pos_ms = -1;
    st.seek_target_ms = -1;
    return st;
}

int main(void)
{
    printf("position rules\n");
    {
        /* MKV with subtitles, j in the preroll: the pipeline gives the first
         * cue (9200 ms), the decoder then 89 ms */
        PosInputs in = playing(30, 9200);
        PosState st = fresh();
        in.playing = FALSE;
        expect("preroll: text sink time is no position", computePosition(&in, &st), 0);
    }
    {
        /* HLS: the decoder still has 62 s of the stream before, the
         * pipeline 1 s */
        PosInputs in = playing(62084, 1000);
        PosState st = fresh();
        expect("stale decoder time: no more than played (0)", computePosition(&in, &st), 0);
        expect("stale: not synced yet", st.dec_synced, FALSE);
    }
    {
        /* stalestart_nob: the decoder has the PTS of the run before, the
         * pipeline time is the data in the sinks (1920 ms 0.2 s after PLAY):
         * the time played */
        PosInputs in = playing(95442717, 1920);
        PosState st = fresh();
        st.dec_wait_since_us = NOW_US - 200000;
        expect("stale decoder, pipeline ahead: the time played", computePosition(&in, &st), 200);
        in = playing(95442717, 150);
        expect("stale decoder, pipeline behind: the pipeline time", computePosition(&in, &st), 150);
    }
    {
        /* ARD live: raw PTS for 200 ms, the pipeline even further */
        PosInputs in = playing(7192825, 1249253700);
        PosState st = fresh();
        st.dec_synced = TRUE;
        st.first_play_at_ms = NOW_MS - 200;
        expect("live raw PTS in the first 3 s: 0", computePosition(&in, &st), 0);
        st.first_play_at_ms = NOW_MS - 4000;
        expect("the same time after 3 s: taken", computePosition(&in, &st), 7192825);
    }
    {
        /* live HLS with WebVTT: the text sink pulls the pipeline to 600 s */
        PosInputs in = playing(9000, 600000);
        PosState st = fresh();
        st.dec_synced = TRUE;
        st.first_play_at_ms = NOW_MS - 10000;
        expect("decoder far behind the pipeline: the decoder", computePosition(&in, &st), 9000);
    }
    {
        /* timing_mp4_local: the decoder PTS of the run before (2702 ms),
         * below the pipeline (the data in the sinks), 0.2 s after PLAY */
        PosInputs in = playing(2702, 4000);
        PosState st = fresh();
        st.dec_synced = TRUE;
        st.first_play_at_ms = NOW_MS - 200;
        expect("file, stale decoder below the pipeline: 0", computePosition(&in, &st), 0);
        in.decoder_ns = MS(1200);
        expect("file, 1.2 s after 0.2 s played: taken", computePosition(&in, &st), 1200);
        st.first_play_at_ms = NOW_MS - 2800;
        in.decoder_ns = MS(4798);
        expect("file ahead after 1 s (ts_wrap): taken", computePosition(&in, &st), 4798);
        st.first_play_at_ms = NOW_MS - 4000;
        in.decoder_ns = MS(9000);
        expect("file after 3 s: taken", computePosition(&in, &st), 9000);
    }
    {
        /* ZDF live: the raw PTS before PLAYING (no first_play_at yet) */
        PosInputs in = playing(10792952, 20000000);
        PosState st = fresh();
        st.dec_synced = TRUE;
        in.live = TRUE;
        expect("live raw PTS before PLAYING: 0", computePosition(&in, &st), 0);
        in.decoder_ns = MS(1064);
        expect("live 1064 ms: taken", computePosition(&in, &st), 1064);
        in.live = FALSE;
        in.decoder_ns = MS(9000);
        expect("no PLAYING after a position came: taken", computePosition(&in, &st), 9000);
    }
    {
        /* a dvb sink before its first frame: far ahead of the pipeline */
        PosInputs in = playing(95442641, 5000);
        PosState st = fresh();
        st.dec_synced = TRUE;
        st.last_pos_ms = 4000;
        expect("decoder far ahead: the last position", computePosition(&in, &st), 4000);
    }
    {
        /* playbin3: gf 50, the decoder starts again near 0 */
        PosInputs in = playing(4600, 61440);
        PosState st = fresh();
        in.playbin3 = TRUE;
        st.dec_synced = TRUE;
        st.seek_target_pending = TRUE;
        st.seek_target_ms = 50000;
        st.seek_started_ms = NOW_MS - 5000;
        expect("playbin3 after a seek: from the target", computePosition(&in, &st), 50000);
        expect("playbin3: the seek is done", st.seek_target_pending, FALSE);
        in.decoder_ns = MS(6600);
        expect("playbin3: the offset stays", computePosition(&in, &st), 52000);
    }
    {
        /* playbin3: the seek landed on a keyframe before the target */
        PosInputs in = playing(44000, 61440);
        PosState st = fresh();
        in.playbin3 = TRUE;
        st.dec_synced = TRUE;
        st.seek_target_pending = TRUE;
        st.seek_target_ms = 50000;
        st.seek_started_ms = NOW_MS - 1000;
        expect("playbin3 keyframe before the target: no offset", computePosition(&in, &st), 44000);
    }
    {
        /* --start 5 on an HTTP TS: the seek target is consumed, the decoder
         * time still counts as stale - the pipeline time, not 0 */
        PosInputs in = playing(9894, 4000);
        PosState st = fresh();
        st.seek_target_ms = 5000;
        st.dec_wait_since_us = NOW_US - 1000000;
        expect("--start, stale decoder: the pipeline time", computePosition(&in, &st), 4000);
    }
    {
        /* a decoder without a time (HiSilicon): the pipeline position */
        PosInputs in = playing(-1, 12000);
        PosState st = fresh();
        st.dec_synced = TRUE;
        st.first_play_at_ms = NOW_MS - 10000;
        expect("no decoder time: the pipeline", computePosition(&in, &st), 12000);
        st = fresh();
        st.dec_synced = TRUE;
        st.first_play_at_ms = NOW_MS - 300;
        in.pipeline_ns = MS(6805);
        expect("playbin3, no decoder time at the start, pipeline ramps: 0", computePosition(&in, &st), 0);
        st = fresh();
        st.first_play_at_ms = NOW_MS - 500;
        in.pipeline_ns = MS(7192947);
        expect("no decoder time, live time in the first 3 s: 0", computePosition(&in, &st), 0);
    }
    {
        /* own DASH pipeline: its position is the download */
        PosInputs in = playing(-1, 61418);
        PosState st = fresh();
        in.dash_pipeline = TRUE;
        st.last_pos_ms = 3000;
        expect("DASH without a decoder time: the last position", computePosition(&in, &st), 3000);
    }
    {
        /* paused after gf 600: the decoder keeps the old time */
        PosInputs in = playing(3000, 600000);
        PosState st = fresh();
        in.playing = FALSE;
        st.dec_synced = TRUE;
        st.seek_target_pending = TRUE;
        st.seek_target_ms = 600000;
        st.last_pos_ms = 600000;
        expect("paused after a seek: the target", computePosition(&in, &st), 600000);
    }
    {
        PosInputs in = playing(5000, 5000);
        PosState st = fresh();
        in.prerolled = FALSE;
        expect("not prerolled, no position yet: none", computePosition(&in, &st), -1);
    }
    {
        /* hlive_freeze: the playlist stood still, the decoder came back
         * 1.3 s lower (42088 -> 40833 ms) */
        PosInputs in = playing(40833, 40833);
        PosState st = fresh();
        in.live = TRUE;
        st.dec_synced = TRUE;
        st.last_pos_ms = 42088;
        expect("live, no seek: does not go back", computePosition(&in, &st), 42088);
        in = playing(50168, 50168);
        in.live = TRUE;
        expect("live: on again once the time is there", computePosition(&in, &st), 50168);
    }
    {
        /* the same on a stream with a length: the decoder time counts */
        PosInputs in = playing(40833, 40833);
        PosState st = fresh();
        st.dec_synced = TRUE;
        st.last_pos_ms = 42088;
        expect("VOD: back is back", computePosition(&in, &st), 40833);
    }
    {
        /* live, a seek back 3 s ago: the new time counts */
        PosInputs in = playing(30000, 30000);
        PosState st = fresh();
        in.live = TRUE;
        st.dec_synced = TRUE;
        st.last_pos_ms = 40000;
        st.seek_target_ms = 30000;
        st.seek_started_ms = NOW_MS - 3000;
        expect("live after a seek back: the new time", computePosition(&in, &st), 30000);
    }
    {
        /* HLS VOD whose time stamps start at 10 s (Apple
         * bipbop_adv_example_hevc, playbin): the decoder gave 9940 ms at the
         * first picture and 11616 ms 1.6 s later; exteplayer3 / playbin3
         * count from 0. The length is not known for the first moment */
        PosState st = fresh();
        st.dec_synced = TRUE;
        st.first_play_at_ms = NOW_MS - 50;
        PosInputs in = playing(9990, 11000);
        in.hls = TRUE;
        in.live = TRUE;
        expect("HLS 10 s stamps: the start is not 10 s", computePosition(&in, &st), 50);
        in = playing(10540, 11000);
        in.hls = TRUE;
        in.now_us = NOW_US + 500000;
        expect("HLS 10 s stamps: from the start", computePosition(&in, &st), 600);
        in = playing(11640, 12000);
        in.hls = TRUE;
        in.now_us = NOW_US + 1600000;
        expect("HLS 10 s stamps: offset learnt", computePosition(&in, &st), 1700);
        expect("HLS 10 s stamps: the offset", st.start_offset_ms, 9990 - 50);
        /* a seek to 300 s lands at the time stamp 310 s */
        st.seek_target_ms = 300000;
        st.seek_target_pending = FALSE;
        in = playing(310940, 311000);
        in.hls = TRUE;
        in.now_us = NOW_US + 9000000;
        expect("HLS 10 s stamps: after a seek", computePosition(&in, &st), 301000);
    }
    {
        /* an HLS from 0 (ffmpeg TS starts at 1.4 s): no offset */
        PosState st = fresh();
        st.dec_synced = TRUE;
        st.first_play_at_ms = NOW_MS - 1200;
        PosInputs in = playing(2600, 3000);
        in.hls = TRUE;
        expect("HLS from 1.4 s: as it is", computePosition(&in, &st), 2600);
        expect("HLS from 1.4 s: decided, no offset", st.offset_done && 0 == st.start_offset_ms, 1);
    }
    {
        /* a live HLS: its time (hours) is no start offset */
        PosState st = fresh();
        st.dec_synced = TRUE;
        st.first_play_at_ms = NOW_MS - 4000;
        PosInputs in = playing(7192825, 7192900);
        in.hls = TRUE;
        in.live = TRUE;
        computePosition(&in, &st);
        expect("live HLS: no offset", st.start_offset_ms, 0);
    }
    return g_failed;
}
