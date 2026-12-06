#!/bin/sh
# Smoke test of a built gstplayer2 / gst-ifdsrc on the oldest GStreamer the
# player supports: runs inside an Ubuntu 20.04 container of the target
# architecture (GStreamer 1.16.3, under qemu-user), the media come from the
# runner.
# usage: smoke.sh <dir with gstplayer2 + libgstifdsrc.so> <media dir> <version>
set -u
B=$1
M=$2
V=$3
fail=0
ok() { echo "ok:   $1"; }
bad() { echo "FAIL: $1"; fail=1; }

gst-launch-1.0 --version | head -2
for f in sample.mkv sample.mp4 sample.ts; do
    err=/tmp/smoke-$f.err
    # fakesink plays as fast as it can: the 6 s file ends by itself; "q"
    # after 45 s (decoding under qemu-user) if it did not
    # (the pipeline waits for the sleep too: the player writes its own
    # exit code and end time)
    t0=$(date +%s)
    (sleep 45; echo q) | { timeout 90 "$B/gstplayer2" "$M/$f" -v fakesink -a fakesink > /dev/null 2> "$err"
                           echo $? > /tmp/rc; date +%s > /tmp/end; }
    rc=$(cat /tmp/rc)
    secs=$(( $(cat /tmp/end) - t0 ))
    if grep -q "\"GSTPLAYER_EXTENDED\":{[^}]*\"version\":$V" "$err"; then ok "$f: version $V"; else bad "$f: GSTPLAYER_EXTENDED version $V"; fi
    if grep -q '"PLAYBACK_PLAY":{[^}]*"sts":0' "$err"; then ok "$f: PLAYBACK_PLAY sts 0"; else bad "$f: PLAYBACK_PLAY sts 0"; fi
    if grep -q '"a_l"' "$err"; then ok "$f: audio list"; else bad "$f: a_l"; fi
    # the video track, or the message about a missing video decoder (the
    # avdec_h264 of the aarch64 container does not load under qemu-user)
    if grep -q '"v_c":{"id":0' "$err"; then
        ok "$f: video track"
    elif grep -q '"GST_MISSING_PLUGIN":{[^}]*"caps":"video/' "$err"; then
        echo "note: $f: no video decoder in this container, GST_MISSING_PLUGIN reported"
    else
        bad "$f: v_c"
    fi
    # the end of the file: the player exits before the "q" (PLAYBACK_STOP
    # would be its answer to q)
    if [ $secs -lt 45 ] && ! grep -q '"PLAYBACK_STOP"' "$err"; then ok "$f: ends by itself (${secs} s)"; else bad "$f: did not end by itself (${secs} s)"; fi
    if [ $rc = 0 ]; then ok "$f: exit 0"; else bad "$f: exit $rc"; fi
    if [ $fail != 0 ]; then echo "--- stderr of $f"; tail -40 "$err"; fi
done
# the plugin loads and registers ifdsrc for ifd://
if GST_PLUGIN_PATH="$B" gst-inspect-1.0 ifdsrc > /tmp/inspect.txt 2>&1 && grep -q "ifd" /tmp/inspect.txt; then
    ok "gst-ifdsrc: ifdsrc registered"
else
    bad "gst-ifdsrc: gst-inspect-1.0 ifdsrc"
    cat /tmp/inspect.txt
fi
exit $fail
