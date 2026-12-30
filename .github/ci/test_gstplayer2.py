#!/usr/bin/env python3
"""
Headless tests for gstplayer2 (and gst-ifdsrc) on a CI runner.

gstplayer2 is started the way E2iPlayer / ServiceApp start it (getopt command
line, commands on stdin, JSON lines on stderr), with fakesink instead of the
box's dvb sinks. A local HTTP server serves progressive MP4, HLS and DASH
fixtures and records the request headers of every request.

usage: test_gstplayer2.py <gstplayer2 binary> <fixture dir> [<ifdsrc plugin dir>]
"""
import http.server
import itertools
import json
import os
import shutil
import socketserver
import subprocess
import sys
import tempfile
import threading
import time

PLAYER = os.path.abspath(sys.argv[1])
MEDIA = os.path.abspath(sys.argv[2])
IFDSRC_DIR = os.path.abspath(sys.argv[3]) if len(sys.argv) > 3 else None

SINKS = ['-v', 'fakesink', '-a', 'fakesink']
# sinks that keep the clock (fakesink plays as fast as it can): for commands
# that must reach a still playing stream
SYNC_SINKS = ['-v', 'fakevideosink', '-a', 'fakeaudiosink']
HEADERS = {
    'Referer': 'http://referer.example/page',
    'Origin': 'http://origin.example',
    'X-Test': 'e2i-ci',
    'User-Agent': 'GstPlayer2CI/1.0',
    'Cookie': 'a=1; b=2',
}
HEADER_ARGS = []
for key, value in HEADERS.items():
    HEADER_ARGS += ['-H', '%s=%s' % (key, value)]

VERSION = 10048
FAILED = []


# --------------------------------------------------------------- http server
REQUESTS = []
REQUESTS_LOCK = threading.Lock()
# seconds a media segment request waits (0: none), set by a test
SLOW_SEGMENTS = [0]
# /live/: requests so far, how many get the stream
LIVE_SERVES = [0, 0]


class Handler(http.server.SimpleHTTPRequestHandler):
    def __init__(self, *args, **kwargs):
        super().__init__(*args, directory=MEDIA, **kwargs)

    def do_GET(self):
        with REQUESTS_LOCK:
            REQUESTS.append((self.path, dict(self.headers.items())))
        if self.path.startswith('/hang/'):
            # a server that accepts and never answers: the open hangs
            time.sleep(30)
            return None
        if self.path.startswith('/live/'):
            return self.live_ts()
        if self.path.startswith('/redir/'):
            # an Xtream panel: 302 to the edge with a session token
            self.send_response(302)
            self.send_header('Location', 'http://%s/hls/%s?token=1' % (self.headers['Host'], self.path[len('/redir/'):]))
            self.send_header('Content-Length', '0')
            self.end_headers()
            return None
        if self.path.startswith('/range/') or self.path.startswith('/fakerange/'):
            return self.range_file(self.path.startswith('/fakerange/'))
        if SLOW_SEGMENTS[0] and self.path.rsplit('/', 1)[-1].startswith('chunk-'):
            # DASH in about real time: fakesink plays as fast as the data comes
            time.sleep(SLOW_SEGMENTS[0])
        return super().do_GET()

    def live_ts(self):
        # a live TS as an IPTV server sends it: no Content-Length, about 2 s
        # of data, then the server closes the connection. The first
        # LIVE_SERVES[1] requests get the stream, later ones a 404
        with REQUESTS_LOCK:
            LIVE_SERVES[0] += 1
            serve = LIVE_SERVES[0]
        if serve > LIVE_SERVES[1]:
            self.send_error(404)
            return None
        with open(os.path.join(MEDIA, 'two_audio.ts'), 'rb') as f:
            data = f.read()
        self.send_response(200)
        self.send_header('Content-Type', 'video/mp2t')
        self.end_headers()
        step = 188 * 64
        pause = 2.0 / max(1, len(data) // step)
        try:
            for pos in range(0, len(data), step):
                self.wfile.write(data[pos:pos + step])
                self.wfile.flush()
                time.sleep(pause)
        except (BrokenPipeError, ConnectionResetError):
            pass
        self.close_connection = True
        return None

    def range_file(self, fake):
        # /range/<file>: Range as it should be (206 from the offset);
        # /fakerange/<file>: an Xtream catch-up nginx - "Accept-Ranges: 0-<size>",
        # 206 with the asked Content-Range, but the body from byte 0
        path = os.path.join(MEDIA, self.path.split('?')[0].rsplit('/', 1)[-1])
        if not os.path.isfile(path):
            self.send_error(404)
            return None
        with open(path, 'rb') as f:
            data = f.read()
        size = len(data)
        start = 0
        end = size - 1
        rng = self.headers.get('Range', '')
        if rng.startswith('bytes='):
            first, _, last = rng[6:].split(',')[0].partition('-')
            start = int(first) if first.isdigit() else 0
            if last.isdigit() and not fake:
                end = min(int(last), size - 1)
        if start >= size:
            self.send_response(416)
            self.send_header('Content-Range', 'bytes */%d' % size)
            self.end_headers()
            return None
        self.send_response(206 if rng else 200)
        self.send_header('Content-Type', 'video/mp2t')
        self.send_header('Accept-Ranges', ('0-%d' % size) if fake else 'bytes')
        if rng:
            self.send_header('Content-Range', 'bytes %d-%d/%d' % (start, end, size))
        self.send_header('Content-Length', str(end + 1 - start))
        self.end_headers()
        body = data if fake else data[start:end + 1]
        try:
            self.wfile.write(body[:end + 1 - start])
        except (BrokenPipeError, ConnectionResetError):
            pass
        return None

    def log_message(self, fmt, *args):
        pass


class Server(socketserver.ThreadingMixIn, http.server.HTTPServer):
    daemon_threads = True
    allow_reuse_address = True


def start_server():
    server = Server(('127.0.0.1', 0), Handler)
    threading.Thread(target=server.serve_forever, daemon=True).start()
    return server, 'http://127.0.0.1:%d' % server.server_address[1]


# --------------------------------------------------------------- player
class Run(object):
    def __init__(self, args, env=None, timeout=90, commands=None):
        self.args = args
        self.lines = []
        self.json = []
        self.bad_json = []
        self.stdin_closed_at = None
        full_env = dict(os.environ)
        full_env.update(env or {})
        start = time.time()
        proc = subprocess.Popen([PLAYER] + args, stdin=subprocess.PIPE, stdout=subprocess.DEVNULL,
                                stderr=subprocess.PIPE, env=full_env)
        reader = threading.Thread(target=self._read, args=(proc.stderr,), daemon=True)
        reader.start()
        try:
            for delay, cmd in (commands or []):
                time.sleep(delay)
                if proc.poll() is not None:
                    break
                if cmd is None:
                    # the front end goes away: stdin closed
                    self.stdin_closed_at = time.time() - start
                    proc.stdin.close()
                    break
                proc.stdin.write(cmd.encode() + b'\n')
                proc.stdin.flush()
            proc.wait(timeout=max(1, timeout - (time.time() - start)))
            self.timed_out = False
        except subprocess.TimeoutExpired:
            self.timed_out = True
            proc.kill()
            proc.wait()
        except BrokenPipeError:
            proc.wait(timeout=10)
            self.timed_out = False
        reader.join(5)
        self.returncode = proc.returncode
        self.secs = time.time() - start

    def _read(self, pipe):
        for raw in iter(pipe.readline, b''):
            line = raw.decode('utf-8', 'replace').rstrip('\n')
            self.lines.append(line)
            if line.startswith('{'):
                try:
                    self.json.append(json.loads(line))
                except ValueError:
                    self.bad_json.append(line)

    def events(self, key):
        return [obj[key] for obj in self.json if key in obj]

    def dump(self):
        return '\n'.join('    | ' + line for line in self.lines[-40:])


def check(name, cond, detail=''):
    print('  [%s] %s%s' % ('ok' if cond else 'FAIL', name, (' - ' + detail) if (detail and not cond) else ''))
    if not cond:
        FAILED.append(name)
    return cond


def common_checks(tag, run, expect_eos=True):
    check('%s: no invalid JSON lines' % tag, not run.bad_json, repr(run.bad_json[:3]))
    ext = run.events('GSTPLAYER_EXTENDED')
    check('%s: version %d' % (tag, VERSION), [e.get('version') for e in ext] == [VERSION], repr(ext))
    check('%s: feature keys start, c_l, seekms, playbin3, drmkey, gsub' % tag,
          bool(ext) and all(ext[0].get(k) == 1 for k in ('start', 'c_l', 'seekms', 'playbin3', 'drmkey', 'gsub')),
          repr(ext))
    glib = [line for line in run.lines if 'CRITICAL' in line or 'GLib-GObject-WARNING' in line]
    check('%s: no GLib CRITICAL lines' % tag, not glib, repr(glib[:2]))
    play = run.events('PLAYBACK_PLAY')
    check('%s: PLAYBACK_PLAY sts 0' % tag, bool(play) and play[0].get('sts') == 0, repr(play))
    opens = run.events('PLAYBACK_OPEN')
    check('%s: PLAYBACK_OPEN sts 0 once' % tag, [o.get('sts') for o in opens] == [0], repr(opens))
    if expect_eos:
        check('%s: ends by itself' % tag, not run.timed_out)
        check('%s: exit code 0' % tag, run.returncode == 0, 'rc=%r\n%s' % (run.returncode, run.dump()))
        check('%s: no GST_ERROR' % tag, not run.events('GST_ERROR'), repr(run.events('GST_ERROR')))


def header_checks(tag, requests, path_filter, what):
    matched = [(path, hdrs) for path, hdrs in requests if path_filter(path)]
    if not check('%s: %s requested' % (tag, what), bool(matched), 'requests: %r' % [p for p, _ in requests]):
        return
    for path, hdrs in matched:
        missing = []
        for key, value in HEADERS.items():
            got = hdrs.get(key)
            if key == 'Cookie':
                ok = got is not None and 'a=1' in got and 'b=2' in got
            else:
                ok = got == value
            if not ok:
                missing.append('%s=%r' % (key, got))
        check('%s: all headers on %s' % (tag, path), not missing, ', '.join(missing))


# --------------------------------------------------------------- tests
def test_local_file(tmp):
    print('local MP4 file')
    run = Run([os.path.join(MEDIA, 'a.mp4')] + SINKS)
    common_checks('local', run)
    lengths = [e.get('length', 0) for e in run.events('PLAYBACK_LENGTH')]
    check('local: duration reported', any(3.5 < length < 4.5 for length in lengths), repr(lengths))
    check('local: audio track list', bool(run.events('a_l')), run.dump())


def test_escaped_file_name(tmp):
    print('file name with quote and backslash (JSON escaping)')
    weird = os.path.join(tmp, 'we"ird\\name.mp4')
    shutil.copy(os.path.join(MEDIA, 'a.mp4'), weird)
    run = Run([weird] + SINKS)
    common_checks('escape', run)
    files = [e.get('file') for e in run.events('PLAYBACK_PLAY')]
    check('escape: file name round-trips', files == [weird], repr(files))


def test_ifd_missing_error(tmp):
    print('ifd:// without gst-ifdsrc (escaped GST_ERROR)')
    env = {'GST_PLUGIN_PATH': '', 'GST_REGISTRY': os.path.join(tmp, 'reg-noifd.bin')}
    run = Run([os.path.join(MEDIA, 'a.mp4'), '-t', '1000', '-l', '0'] + SINKS, env=env, timeout=30)
    check('ifd-missing: no invalid JSON lines', not run.bad_json, repr(run.bad_json[:3]))
    msgs = [e.get('msg', '') for e in run.events('GST_ERROR') + run.events('GST_MISSING_PLUGIN') + run.events('GST_WARNING')]
    check('ifd-missing: error mentions "ifd" with quotes intact', any('"ifd"' in m or 'IFD' in m for m in msgs),
          repr(msgs) + '\n' + run.dump())


def test_ifd_growing_file(tmp):
    print('growing file through ifd:// (gst-ifdsrc, -t/-l)')
    if not IFDSRC_DIR:
        check('ifd-growing: plugin dir given', False)
        return
    src = os.path.join(MEDIA, 'long.ts')
    data = open(src, 'rb').read()
    dst = os.path.join(tmp, 'growing.ts')
    head = len(data) // 4
    with open(dst, 'wb') as f:
        f.write(data[:head])

    def writer():
        pos = head
        step = max(1, (len(data) - head) // 10)
        while pos < len(data):
            time.sleep(0.4)
            with open(dst, 'ab') as f:
                f.write(data[pos:pos + step])
            pos += step

    env = {'GST_PLUGIN_PATH': IFDSRC_DIR, 'GST_REGISTRY': os.path.join(tmp, 'reg-ifd.bin')}
    t = threading.Thread(target=writer, daemon=True)
    t.start()
    # poll the position like E2iPlayer does, then "t0" once the download is
    # complete (E2iPlayer's setDownloadFileTimeout(0)) so ifdsrc ends at EOF
    commands = [(0.5, 'j')] * 12 + [(0.5, 't0')] + [(0.5, 'j')] * 6
    # -l 0 must not swallow -t (the old getopt handling ignored the value)
    run = Run([dst, '-l', '0', '-t', '3000'] + SINKS, env=env, timeout=60, commands=commands)
    t.join()
    common_checks('ifd-growing', run)
    positions = [e.get('ms', 0) for e in run.events('J')]
    # the file is 8 s long and starts with its first quarter; without ifdsrc
    # (or without the timeout) playback ends at about 2 s
    check('ifd-growing: played past the initial part', bool(positions) and max(positions) > 5000,
          'positions %r\n%s' % (positions, run.dump()))


def test_ifd_throughput(tmp):
    # gst-ifdsrc 1.1.2: a file read through ifd:// at disk speed. The old
    # create() waited 10 ms before every 4 KB block (about 400 KB/s): E2iPlayer's
    # buffered 4K YouTube played at a third of its speed
    print('ifd:// throughput (big.ts, ~12 MB: the old ifdsrc needed about 30 s)')
    if not IFDSRC_DIR:
        check('ifd-throughput: plugin dir given', False)
        return
    src = os.path.join(MEDIA, 'big.ts')
    size = os.path.getsize(src)
    env = {'GST_PLUGIN_PATH': IFDSRC_DIR, 'GST_REGISTRY': os.path.join(tmp, 'reg-ifd-big.bin')}
    # complete file, -t 2000: ifdsrc waits 2 s at the end, then EOS
    run = Run([src, '-l', '0', '-t', '2000'] + SINKS, env=env, timeout=90)
    common_checks('ifd-throughput', run)
    check('ifd-throughput: %d MB in under 15 s' % (size // 1000000), run.secs < 15,
          '%.1f s (%.0f KB/s)' % (run.secs, size / 1000.0 / max(run.secs, 0.1)))


def track_checks(tag, run, width, height, languages=None):
    """tracks must be reported without asking ('al'/'vc'), once they are
    known, and not over and over again"""
    videos = [v for v in run.events('v_c') if v.get('w') and v.get('h')]
    check('%s: v_c with the video size' % tag, any(v['w'] == width and v['h'] == height for v in videos),
          repr(run.events('v_c')) + '\n' + run.dump())
    lists = [tracks for tracks in run.events('a_l') if tracks]
    check('%s: non-empty a_l reported' % tag, bool(lists), repr(run.events('a_l')) + '\n' + run.dump())
    if languages is not None and lists:
        check('%s: a_l languages' % tag, [t.get('n') for t in lists[-1]] == languages, repr(lists))
    check('%s: a_c reported' % tag, any(a.get('id', -1) >= 0 for a in run.events('a_c')), repr(run.events('a_c')))
    # the list may grow while the streams show up, but is only sent again
    # when it changed
    for key in ('a_l', 'a_c', 'v_c'):
        lines = [json.dumps(v, sort_keys=True) for v in run.events(key)]
        unchanged = any(a == b for a, b in itertools.pairwise(lines))
        check('%s: %s only when it changed' % (tag, key), not unchanged and len(lines) <= 8, repr(lines))


def test_tracks_local(tmp):
    print('tracks reported on their own (local MP4)')
    run = Run([os.path.join(MEDIA, 'a.mp4')] + SINKS)
    common_checks('tracks-local', run)
    track_checks('tracks-local', run, 320, 240)


def test_tracks_dash(tmp, base):
    # starts with the 720p representation, switches to 1080p: the new size
    # must be reported although it comes after the start
    print('tracks reported on their own (DASH, 2 audio languages)')
    run = Run(['%s/dash-multi/manifest.mpd' % base] + SINKS, timeout=60)
    common_checks('tracks-dash', run)
    track_checks('tracks-dash', run, 1920, 1080, ['ger', 'eng'])


def test_tracks_ifd_live_mkv(tmp):
    """what E2iPlayer does with a buffered download: ffmpeg merges the
    streams into an MKV that grows while gstplayer2 plays it via ifd://"""
    print('tracks of an MKV written live by ffmpeg, played through ifd://')
    if not IFDSRC_DIR:
        check('tracks-ifd-mkv: plugin dir given', False)
        return
    dst = os.path.join(tmp, 'merged.mkv')
    ffmpeg = subprocess.Popen(['ffmpeg', '-v', 'error', '-y', '-re',
                               '-f', 'lavfi', '-i', 'testsrc=d=10:s=640x360:r=25',
                               '-f', 'lavfi', '-i', 'sine=f=440:d=10',
                               '-c:v', 'libx264', '-g', '25', '-pix_fmt', 'yuv420p', '-c:a', 'aac',
                               '-flush_packets', '1', '-f', 'matroska', dst],
                              stdin=subprocess.DEVNULL)
    deadline = time.time() + 10
    while time.time() < deadline and (not os.path.exists(dst) or os.path.getsize(dst) < 32768):
        time.sleep(0.1)
    env = {'GST_PLUGIN_PATH': IFDSRC_DIR, 'GST_REGISTRY': os.path.join(tmp, 'reg-ifd-mkv.bin')}
    commands = [(0.5, 'j')] * 24 + [(0.5, 't0')] + [(0.5, 'j')] * 6
    run = Run([dst, '-l', '0', '-t', '5000'] + SINKS, env=env, timeout=60, commands=commands)
    ffmpeg.wait(timeout=30)
    common_checks('tracks-ifd-mkv', run)
    track_checks('tracks-ifd-mkv', run, 640, 360)


def test_http(tmp, base, name, path, prefix, segment_ext):
    print('%s over HTTP with -H headers' % name)
    with REQUESTS_LOCK:
        del REQUESTS[:]
    run = Run(['%s/%s' % (base, path)] + SINKS + HEADER_ARGS, timeout=90)
    common_checks(name, run)
    # a network stream that plays ends its buffer display with 100 % (also
    # without buffering messages: no -s / -d here)
    levels = [b.get('percent') for b in run.events('PLAYBACK_BUFFERING')]
    check('%s: PLAYBACK_BUFFERING ends at 100' % name, levels[-1:] == [100], repr(levels))
    with REQUESTS_LOCK:
        requests = list(REQUESTS)
    header_checks(name, requests, lambda p: p == '/' + path, 'manifest/file')
    if segment_ext:
        header_checks(name, requests, lambda p: p.startswith('/' + prefix) and p.endswith(segment_ext), 'segments')


def test_separate_audio(tmp, base):
    # 10039: the sound from a separate url (-x, or YouTube's &suburi= in the
    # url as ServiceApp passes it) - the video-only file alone has no sound
    for tag, args in (('xaudio-http', ['%s/vonly.mp4' % base, '-x', '%s/aonly.m4a' % base] + HEADER_ARGS),
                      ('xaudio-suburi', ['%s/vonly.mp4&suburi=%s/aonly.m4a' % (base, base)] + HEADER_ARGS),
                      ('xaudio-local', [os.path.join(MEDIA, 'vonly.mp4'), '-x', os.path.join(MEDIA, 'aonly.m4a')]),
                      ('xaudio-pb3', ['%s/vonly.mp4' % base, '-x', '%s/aonly.m4a' % base, '--playbin3']),
                      ('xaudio-webm', ['%s/vonly.webm' % base, '-x', '%s/aonly.m4a' % base])):
        print('%s: video + separate audio' % tag)
        with REQUESTS_LOCK:
            del REQUESTS[:]
        # with the clock: fakesink ends a 4 s file before playbin3 has the
        # suburi's stream collection
        run = Run(args + SYNC_SINKS, timeout=60)
        common_checks(tag, run)
        ext = run.events('GSTPLAYER_EXTENDED')
        check('%s: feature key xaudio' % tag, bool(ext) and ext[0].get('xaudio') == 1, repr(ext))
        lists = [tracks for tracks in run.events('a_l') if tracks]
        check('%s: audio track from the separate url' % tag, bool(lists), repr(run.events('a_l')) + '\n' + run.dump())
        videos = [v for v in run.events('v_c') if v.get('w') == 320 and v.get('h') == 240]
        check('%s: video 320x240' % tag, bool(videos), repr(run.events('v_c')))
        # 10041: a WebM video (YouTube's VP9) goes to playbin3, MP4 stays
        want = 3 if tag in ('xaudio-webm', 'xaudio-pb3') else 2
        check('%s: PLAYBIN v %d' % (tag, want), run.events('PLAYBIN') == [{'v': want}], repr(run.events('PLAYBIN')))
        if tag in ('xaudio-http', 'xaudio-suburi'):
            with REQUESTS_LOCK:
                requests = list(REQUESTS)
            check('%s: no request with &suburi= in the path' % tag,
                  not any('suburi' in path for path, _ in requests), repr([p for p, _ in requests]))
            header_checks(tag, requests, lambda p: p == '/aonly.m4a', 'audio file')

    # 10041: indexed (sidx) MP4 pair as YouTube sends it: one on-demand MPD
    # through the proxy, playbin3 - with the suburi the seek failed (sts -1)
    # and fast forward stayed at x1
    tag = 'xaudio-indexed'
    print('%s: indexed video + audio MP4, seek gf6' % tag)
    url = '%s/range/vidx.mp4&suburi=%s/range/aidx.m4a' % (base, base)
    with REQUESTS_LOCK:
        del REQUESTS[:]
    run = Run([url] + HEADER_ARGS + SYNC_SINKS, timeout=60, commands=[(2, 'gf6'), (1.5, 'j'), (0.3, 'q')])
    common_checks(tag, run, expect_eos=False)
    check('%s: played with playbin3 (the MPD)' % tag, {'v': 3} in run.events('PLAYBIN'), repr(run.events('PLAYBIN')))
    check('%s: audio track' % tag, any(tracks for tracks in run.events('a_l')), repr(run.events('a_l')))
    seeks = run.events('PLAYBACK_SEEK_ABS')
    check('%s: seek sts 0' % tag, bool(seeks) and seeks[0].get('sts') == 0, repr(seeks) + '\n' + run.dump())
    js = [j.get('ms', 0) for j in run.events('J')]
    check('%s: position after the seek >= 6 s' % tag, bool(js) and js[-1] >= 6000, repr(js) + '\n' + run.dump())
    with REQUESTS_LOCK:
        requests = list(REQUESTS)
    ranged = [p for p, h in requests if p.startswith('/range/') and 'Range' in h]
    check('%s: segments by Range' % tag, len(ranged) >= 2, repr([p for p, _ in requests]))


def segments(requests, prefix):
    """representation ids of the media segments fetched below prefix"""
    ids = set()
    for path, _ in requests:
        name = path.rsplit('/', 1)[-1]
        if path.startswith('/' + prefix) and name.startswith('chunk-'):
            ids.add(name.split('-')[1])
    return ids


def test_dash_variants(tmp, base):
    for name in ('vonly', 'aonly', 'hevc', 'eac3'):
        print('DASH %s' % name)
        run = Run(['%s/dash-%s/manifest.mpd' % (base, name)] + SINKS, timeout=60)
        common_checks('dash-' + name, run)
        lengths = [e.get('length', 0) for e in run.events('PLAYBACK_LENGTH')]
        check('dash-%s: prerolled (length reported)' % name, any(length > 10 for length in lengths),
              repr(lengths) + '\n' + run.dump())


def test_dash_multi(tmp, base):
    url = '%s/dash-multi/manifest.mpd' % base

    print('DASH 720p + 1080p, 2 audio languages (default)')
    with REQUESTS_LOCK:
        del REQUESTS[:]
    run = Run([url] + SINKS, timeout=60, commands=[(3, 'al')])
    common_checks('dash-multi', run)
    with REQUESTS_LOCK:
        segs = segments(REQUESTS, 'dash-multi/')
    check('dash-multi: 1080p representation used', '1' in segs, repr(sorted(segs)))
    check('dash-multi: first audio language played, second not downloaded', '2' in segs and '3' not in segs, repr(sorted(segs)))
    lists = run.events('a_l')
    names = [t.get('n') for t in lists[-1]] if lists else []
    check('dash-multi: audio track list has both languages', names == ['ger', 'eng'], repr(lists))

    print('DASH -M 1280x720')
    with REQUESTS_LOCK:
        del REQUESTS[:]
    run = Run([url, '-M', '1280x720'] + SINKS, timeout=60)
    common_checks('dash-multi-M', run)
    with REQUESTS_LOCK:
        segs = segments(REQUESTS, 'dash-multi/')
    check('dash-multi-M: only the 720p representation', '0' in segs and '1' not in segs, repr(sorted(segs)))

    print('DASH -i 1 (second audio language)')
    with REQUESTS_LOCK:
        del REQUESTS[:]
    run = Run([url, '-i', '1'] + SINKS, timeout=60)
    common_checks('dash-multi-i1', run)
    with REQUESTS_LOCK:
        segs = segments(REQUESTS, 'dash-multi/')
    check('dash-multi-i1: second language played', '3' in segs and '2' not in segs, repr(sorted(segs)))
    check('dash-multi-i1: one a_s answer for -i', run.events('a_s') == [{'id': 1, 'sts': 0}], repr(run.events('a_s')))


def test_dash_switch(tmp, base):
    # "a1" while playing: the audio branch is rebuilt behind the second
    # adaptation set, which dashdemux downloads from then on
    print('DASH audio switch while playing (a1)')
    url = '%s/dash-multi/manifest.mpd' % base
    with REQUESTS_LOCK:
        del REQUESTS[:]
    # the DASH pipeline feeds the sinks without decoders: fakesink (the
    # fakeaudiosink takes raw audio only), slowed down by the server
    SLOW_SEGMENTS[0] = 0.7
    try:
        run = Run([url] + SINKS, timeout=60, commands=[(2, 'a1')])
    finally:
        SLOW_SEGMENTS[0] = 0
    common_checks('dash-switch', run)
    with REQUESTS_LOCK:
        segs = segments(REQUESTS, 'dash-multi/')
    check('dash-switch: a_s sts 0', {'id': 1, 'sts': 0} in run.events('a_s'), repr(run.events('a_s')))
    check('dash-switch: second language downloaded after the switch', '3' in segs, repr(sorted(segs)))
    check('dash-switch: a_c follows', any(a.get('id') == 1 for a in run.events('a_c')), repr(run.events('a_c')))


def test_two_audio_ts(tmp):
    # MP2 + AC-3 in a TS: the first a_l must already hold both tracks
    print('TS with two audio tracks (first a_l complete, extra keys)')
    run = Run([os.path.join(MEDIA, 'two_audio.ts')] + SINKS, timeout=60)
    common_checks('two-audio-ts', run)
    lists = [tracks for tracks in run.events('a_l') if tracks]
    check('two-audio-ts: first a_l has both tracks', bool(lists) and len(lists[0]) == 2, repr(lists))
    if lists:
        last = lists[-1]
        check('two-audio-ts: descriptions MP2 / Dolby Digital',
              sorted(t.get('d') for t in last) == ['Dolby Digital', 'MP2'], repr(last))
        check('two-audio-ts: channels and sample rate', all(t.get('c', 0) > 0 and t.get('sr', 0) > 0 for t in last),
              repr(last))


def test_hdmv_audio(tmp):
    # 10044: a Blu-ray M2TS (HDMV) - tsdemux made no pad for DTS (0x82) and
    # called AC-3 (0x81) E-AC-3; the PMT is changed on its way in
    for pb3 in (False, True):
        tag = 'hdmv-audio%s' % (' pb3' if pb3 else '')
        print('Blu-ray M2TS with AC-3 + DTS (%s)' % ('playbin3' if pb3 else 'playbin'))
        run = Run([os.path.join(MEDIA, 'bd_ac3_dts.m2ts')] + SYNC_SINKS, timeout=40,
                  commands=[(2.5, 'ai1'), (1, 'al'), (0.5, 'q')],
                  env={'GSTPLAYER2_PLAYBIN3': '1'} if pb3 else None)
        common_checks(tag, run, expect_eos=False)
        lists = [tracks for tracks in run.events('a_l') if tracks]
        last = lists[-1] if lists else []
        check(tag + ': two audio tracks', len(last) == 2, repr(lists) + '\n' + run.dump())
        check(tag + ': AC-3 and DTS', len(last) == 2 and last[0].get('d') == 'Dolby Digital' and
              'E-AC-3' not in last[0].get('e', '') and 'DTS' in last[1].get('e', '') + last[1].get('d', ''), repr(last))
        check(tag + ': languages eng / ger', [t.get('n') for t in last] == ['eng', 'ger'], repr(last))
        check(tag + ': switch to DTS', {'id': 1, 'sts': 0} in run.events('a_s'), repr(run.events('a_s')))


def test_live_reconnect(tmp, base):
    # the server closes a live TS three times: the source opens it again in
    # the same process, the 404 after it ends playback after 5 tries in a row
    for pb3 in (False, True):
        tag = 'live-reconnect%s' % (' pb3' if pb3 else '')
        print('live TS closed by the server (%s)' % ('playbin3' if pb3 else 'playbin'))
        LIVE_SERVES[0], LIVE_SERVES[1] = 0, 3
        run = Run([base + '/live/stream.ts'] + SYNC_SINKS, timeout=60,
                  env={'GSTPLAYER2_PLAYBIN3': '1'} if pb3 else None)
        warnings = [w for w in run.events('GST_WARNING') if 'reconnect' in w]
        check(tag + ': ended', not run.timed_out, run.dump())
        check(tag + ': opened', any(o.get('sts') == 0 for o in run.events('PLAYBACK_OPEN')), run.dump())
        check(tag + ': the source opened the stream again', len(warnings) >= 2, repr(warnings) + '\n' + run.dump())
        check(tag + ': all served streams requested', LIVE_SERVES[0] >= 4, 'requests %d' % LIVE_SERVES[0])
        check(tag + ': gave up after 5 in a row', LIVE_SERVES[0] <= 3 + 6 and len(warnings) <= 3 + 5,
              'requests %d, warnings %d' % (LIVE_SERVES[0], len(warnings)))
        check(tag + ': no restart of the pipeline', not run.events('PLAYBIN')[1:], repr(run.events('PLAYBIN')))


def test_fake_range(tmp, base):
    # 10041: a server that only pretends to seek (Accept-Ranges not "bytes",
    # every Range answered from byte 0) - seeks and winding are refused, the
    # stream plays on; a server with real ranges still seeks
    for fake in (True, False):
        tag = 'fake-range' if fake else 'real-range'
        path = '/%s/long.ts' % ('fakerange' if fake else 'range')
        print('%s: gf5, f4 on %s' % (tag, path))
        with REQUESTS_LOCK:
            del REQUESTS[:]
        run = Run([base + path] + SYNC_SINKS, timeout=40,
                  commands=[(2, 'gf5'), (1, 'f4'), (1, 'j'), (0.5, 'c')])
        common_checks(tag, run)
        seeks = run.events('PLAYBACK_SEEK_ABS')
        ffwd = run.events('PLAYBACK_FASTFORWARD')
        warnings = [w for w in run.events('GST_WARNING') if 'does not seek' in w.get('msg', '')]
        with REQUESTS_LOCK:
            ranged = [h for p, h in REQUESTS if p == path and 'Range' in h and not h['Range'].startswith('bytes=0-')]
        if fake:
            check(tag + ': seek refused (sts -1)', bool(seeks) and seeks[0].get('sts') == -1, repr(seeks))
            check(tag + ': fast forward refused (sts -1)', bool(ffwd) and ffwd[0].get('sts') == -1, repr(ffwd))
            check(tag + ': one warning', len(warnings) == 1 and 'Accept-Ranges: 0-' in warnings[0].get('msg', ''),
                  repr(run.events('GST_WARNING')))
            check(tag + ': no Range request after the start', not ranged, repr(ranged))
            js = [j.get('ms', 0) for j in run.events('J')]
            check(tag + ': plays on from where it was (no jump to 5 s)', bool(js) and js[0] < 4800, repr(js))
        else:
            check(tag + ': seek done (sts 0)', bool(seeks) and seeks[0].get('sts') == 0, repr(seeks))
            check(tag + ': no warning', not warnings, repr(warnings))


def test_stdin_eof(tmp):
    # the front end dies: closed stdin must end the player like "q"
    print('stdin closed while playing')
    run = Run([os.path.join(MEDIA, 'two_audio.ts')] + SYNC_SINKS, timeout=30,
              commands=[(1, None)])
    check('stdin-eof: ended', not run.timed_out, run.dump())
    check('stdin-eof: within 5 s of the close', run.stdin_closed_at is not None and run.secs - run.stdin_closed_at < 5,
          'closed at %r, ended at %.1f' % (run.stdin_closed_at, run.secs))
    check('stdin-eof: PLAYBACK_STOP eof', any(s.get('eof') == 1 for s in run.events('PLAYBACK_STOP')),
          repr(run.events('PLAYBACK_STOP')) + '\n' + run.dump())


def test_chapters(tmp):
    print('MKV chapters (c_l, cl)')
    run = Run([os.path.join(MEDIA, 'chapters.mkv')] + SYNC_SINKS, timeout=60, commands=[(1, 'cl')])
    common_checks('chapters', run)
    lists = [c for c in run.events('c_l') if c]
    check('chapters: c_l with two chapters', bool(lists) and len(lists[0]) == 2, repr(run.events('c_l')))
    if lists:
        c = lists[0]
        check('chapters: titles and start times', [x.get('t') for x in c] == ['Intro', 'Main part']
              and c[0].get('s') == 0 and 4900 <= c[1].get('s', 0) <= 5100, repr(c))


def test_radio_title(tmp):
    print('audio only with title / artist (m_t)')
    run = Run([os.path.join(MEDIA, 'radio.mp3')] + SINKS, timeout=60)
    common_checks('radio', run)
    titles = run.events('m_t')
    check('radio: m_t "Some Artist - Song Title"',
          any(t.get('rt') == 'Some Artist - Song Title' and t.get('t') == 'Song Title' and t.get('a') == 'Some Artist'
              for t in titles), repr(titles))
    print('video with a title tag (no m_t)')
    run = Run([os.path.join(MEDIA, 'chapters.mkv')] + SINKS, timeout=60)
    check('video: no m_t', not run.events('m_t'), repr(run.events('m_t')))
    print('video with a subtitle track named "English" and -e (no m_t)')
    run = Run([os.path.join(MEDIA, 'subtitled.mkv'), '-e'] + SINKS, timeout=60)
    check('subtitle name: no m_t', not run.events('m_t'), repr(run.events('m_t')))


def test_playbin3(tmp, base):
    # --playbin3: tracks from the stream collection, a switch by
    # select-streams, HLS through hlsdemux / hlsdemux2
    print('--playbin3: TS with two audio tracks, switch to the second')
    run = Run([os.path.join(MEDIA, 'two_audio.ts'), '--playbin3'] + SYNC_SINKS, timeout=60,
              commands=[(2, 'al'), (0.5, 'a1'), (1.5, 'ac'), (0.5, 'q')])
    common_checks('pb3-ts', run)
    missing = [line for line in run.lines if 'GST_MISSING_PLUGIN' in line and 'playbin3' in line]
    check('pb3-ts: playbin3 used (no fallback)', not missing, repr(missing))
    lists = [tracks for tracks in run.events('a_l') if tracks]
    check('pb3-ts: a_l has both tracks', bool(lists) and len(lists[-1]) == 2, repr(lists))
    check('pb3-ts: a_s sts 0', {'id': 1, 'sts': 0} in run.events('a_s'), repr(run.events('a_s')))
    check('pb3-ts: a_c follows the switch', bool(run.events('a_c')) and run.events('a_c')[-1].get('id') == 1,
          repr(run.events('a_c')))
    check('pb3-ts: PLAYBIN v 3, forced', run.events('PLAYBIN') == [{'v': 3}], repr(run.events('PLAYBIN')))
    print('--playbin3: HLS over HTTP')
    run = Run(['%s/hls/index.m3u8' % base, '--playbin3'] + SINKS, timeout=90)
    common_checks('pb3-hls', run)
    print('GSTPLAYER2_PLAYBIN3=1: local MP4 file')
    run = Run([os.path.join(MEDIA, 'a.mp4')] + SINKS, env={'GSTPLAYER2_PLAYBIN3': '1'}, timeout=60)
    common_checks('pb3-env', run)
    length = run.events('PLAYBACK_LENGTH')
    check('pb3-env: length', bool(length) and length[-1].get('length', 0) > 0, repr(length))
    check('pb3-env: PLAYBIN v 3', run.events('PLAYBIN') == [{'v': 3}], repr(run.events('PLAYBIN')))
    print('default: HLS over HTTP plays with playbin')
    run = Run(['%s/hls/index.m3u8' % base] + SINKS, timeout=90)
    common_checks('default-hls', run)
    check('default-hls: PLAYBIN v 2', run.events('PLAYBIN') == [{'v': 2}], repr(run.events('PLAYBIN')))
    for tag, extra in (('redirect-hls', []), ('redirect-hls-pb3', ['--playbin3'])):
        # 10042: the playlist check and playbin ask a redirecting server
        # once - a second request was a second session at an IPTV panel
        print('%s: HLS behind a 302 (an Xtream panel)' % tag)
        with REQUESTS_LOCK:
            del REQUESTS[:]
        run = Run(['%s/redir/index.m3u8' % base] + extra + SINKS, timeout=90)
        common_checks(tag, run)
        with REQUESTS_LOCK:
            panel = [p for p, h in REQUESTS if p.startswith('/redir/')]
        check(tag + ': one request to the redirecting URI', len(panel) == 1, repr(panel))
    print('--playbin / GSTPLAYER2_PLAYBIN3=0: playbin')
    run = Run(['%s/hls/index.m3u8' % base, '--playbin'] + SINKS, timeout=90)
    common_checks('force-pb2', run)
    check('force-pb2: PLAYBIN v 2', run.events('PLAYBIN') == [{'v': 2}], repr(run.events('PLAYBIN')))
    run = Run(['%s/hls/index.m3u8' % base] + SINKS, env={'GSTPLAYER2_PLAYBIN3': '0'}, timeout=90)
    check('env-pb2: PLAYBIN v 2', run.events('PLAYBIN') == [{'v': 2}], repr(run.events('PLAYBIN')))


def test_controls(tmp, base):
    # 10026: rewind on its timer, subtitles off, a seek before the preroll,
    # the details of an HTTP error
    print('rewind b4, subtitles off s-1')
    run = Run([os.path.join(MEDIA, 'chapters.mkv')] + SYNC_SINKS, timeout=40,
              commands=[(2, 'gf8'), (1.5, 'j'), (0.2, 'b4'), (1.2, 'j'), (0.2, 'c'), (0.8, 's-1'), (0.5, 'q')])
    common_checks('controls', run, expect_eos=False)
    back = run.events('PLAYBACK_FASTBACKWARD')
    check('controls: PLAYBACK_FASTBACKWARD sts 0', bool(back) and back[0].get('sts') == 0, repr(back))
    js = [j.get('ms', 0) for j in run.events('J')]
    peak = max(js) if js else 0
    after = js[js.index(peak) + 1:] if js else []
    check('controls: rewind goes back (2 s or more below the highest position)',
          any(v <= peak - 2000 for v in after), repr(js) + '\n' + run.dump())
    check('controls: s-1 answered', {'id': -1, 'sts': 0} in run.events('s_s'), repr(run.events('s_s')))
    # 10036: the start / the end of fast forward / rewind as exteplayer3
    print('fast forward f8 to the end, rewind b8 to the start: PLAYBACK_TRICK_END')
    for tag, cmds, want in (('trick-end', [(2, 'f8'), (3, 'j'), (0.5, 'q')], 1),
                            ('trick-start', [(2, 'gf8'), (1, 'b8'), (3, 'j'), (0.5, 'q')], -1)):
        run = Run([os.path.join(MEDIA, 'chapters.mkv')] + SYNC_SINKS, timeout=30, commands=cmds)
        ends = run.events('PLAYBACK_TRICK_END')
        check('%s: PLAYBACK_TRICK_END dir %d' % (tag, want), ends[:1] == [{'dir': want}], repr(ends) + '\n' + run.dump())
    print('seek before the preroll')
    run = Run([os.path.join(MEDIA, 'chapters.mkv')] + SYNC_SINKS, timeout=30,
              commands=[(0, 'gf6'), (2.5, 'j'), (0.2, 'q')])
    js = [j.get('ms', 0) for j in run.events('J')]
    check('early-seek: taken once it plays', bool(js) and js[-1] >= 6000, repr(js) + '\n' + run.dump())
    print('HTTP 404: GST_ERROR with domain and status')
    run = Run(['%s/missing.mp4' % base] + SINKS, timeout=30)
    errors = run.events('GST_ERROR')
    check('http-404: GST_ERROR resource / 404 / fatal',
          any(e.get('domain') == 'resource' and e.get('http') == 404 and e.get('fatal') == 1 for e in errors),
          repr(errors))
    # 10041: the errors that follow (internal data stream error, typefind)
    # are warnings - ServiceApp takes the last GST_ERROR, it must keep the 404
    check('http-404: only one GST_ERROR', len(errors) == 1, repr(errors) + '\n' + repr(run.events('GST_WARNING')))
    check('http-404: ends by itself', not run.timed_out)
    opens = run.events('PLAYBACK_OPEN')
    check('http-404: PLAYBACK_OPEN sts < 0, exit code 10 (as exteplayer3)',
          bool(opens) and opens[-1].get('sts', 0) < 0 and run.returncode == 10,
          'rc=%r %r' % (run.returncode, opens))
    # q / stdin closed while the open hangs: exit code 11 within about 1 s
    for tag, cmd in (('quit-opening', 'q'), ('eof-opening', None)):
        print('%s: %s while the server does not answer' % (tag, 'q' if cmd else 'stdin closed'))
        run = Run(['%s/hang/a.mp4' % base] + SINKS, timeout=20, commands=[(1.5, cmd)])
        check('%s: exit code 11' % tag, run.returncode == 11, 'rc=%r\n%s' % (run.returncode, run.dump()))
        check('%s: ended within 3 s' % tag, not run.timed_out and run.secs < 4.5, '%.1f s' % run.secs)
        check('%s: PLAYBACK_STOP opening' % tag, any(s.get('opening') == 1 for s in run.events('PLAYBACK_STOP')),
              run.dump())


def test_commands(tmp, base):
    # invalid commands: no seek to 0 for "gf" without a number, no nan in a
    # line, f0 as f1, a switch to a track that is not there refused also
    # while paused (the switch waits for PLAYING there)
    print('invalid commands: gf, gfnan, gfinf, f, f0, paused a7')
    run = Run([os.path.join(MEDIA, 'chapters.mkv')] + SYNC_SINKS, timeout=30,
              commands=[(1.5, 'gf'), (0.2, 'gfnan'), (0.2, 'gfinf'), (0.2, 'f'), (0.2, 'f0'), (0.3, 'j'),
                        (0.2, 'p'), (0.5, 'a7'), (0.2, 'c'), (0.3, 'q')])
    common_checks('commands', run, expect_eos=False)
    check('commands: no seek for gf / gfnan / gfinf', not run.events('PLAYBACK_SEEK_ABS'),
          repr(run.events('PLAYBACK_SEEK_ABS')))
    check('commands: no nan / inf in a line',
          not [line for line in run.lines if any(v in line for v in (':nan', ':-nan', ':inf', ':-inf'))], run.dump())
    ffwd = run.events('PLAYBACK_FASTFORWARD')
    check('commands: f without a number unanswered, f0 as f1', [f.get('speed') for f in ffwd] == [1], repr(ffwd))
    js = [j.get('ms', 0) for j in run.events('J')]
    check('commands: still playing on (no jump to 0)', bool(js) and js[-1] >= 1500, repr(js) + '\n' + run.dump())
    check('commands: a7 while paused refused', {'id': 7, 'sts': -1} in run.events('a_s'), repr(run.events('a_s')))

    # -i <n>: the position in a_l (as "ai<n>"), as E2iPlayer passes it
    print('-i 1: the second audio track of a TS')
    run = Run([os.path.join(MEDIA, 'two_audio.ts'), '-i', '1'] + SYNC_SINKS, timeout=30,
              commands=[(2, 'ac'), (0.3, 'q')])
    common_checks('i-pos', run, expect_eos=False)
    check('i-pos: one a_s answer for -i', run.events('a_s') == [{'id': 1, 'sts': 0}], repr(run.events('a_s')))
    check('i-pos: the second track plays', any(a.get('id') == 1 for a in run.events('a_c')),
          repr(run.events('a_c')) + '\n' + run.dump())

    # l on a live stream (no length): answered with 0 once it is open -
    # ServiceApp asks every 0.5 s until it gets one
    print('l on a live TS (unknown length)')
    LIVE_SERVES[0], LIVE_SERVES[1] = 0, 3
    run = Run([base + '/live/stream.ts'] + SYNC_SINKS, timeout=30,
              commands=[(2, 'l'), (0.3, 'l'), (0.3, 'l'), (0.3, 'l'), (0.3, 'q')])
    lengths = run.events('PLAYBACK_LENGTH')
    check('live-l: no invalid JSON lines', not run.bad_json, repr(run.bad_json[:3]))
    check('live-l: opened', any(o.get('sts') == 0 for o in run.events('PLAYBACK_OPEN')), run.dump())
    check('live-l: every l answered', len(lengths) >= 4 and all(e.get('sts') == 0 for e in lengths),
          repr(lengths) + '\n' + run.dump())


def test_log(tmp):
    # 10029: --log copies the JSON lines into a file (with the time) and
    # takes GStreamer's debug output; the front end still gets every line
    log = os.path.join(tmp, 'gst2.log')
    print('--log <file>: local MP4 file')
    run = Run([os.path.join(MEDIA, 'a.mp4'), '--log', log, '-L', '3'] + SYNC_SINKS, timeout=60, commands=[(2, 'q')])
    common_checks('log', run)
    check('log: PLAYBACK_STOP still on stderr', bool(run.events('PLAYBACK_STOP')), run.dump())
    text = open(log, encoding='utf-8', errors='replace').read() if os.path.exists(log) else ''
    check('log: the file has the JSON lines', 'PLAYBACK_PLAY' in text and 'PLAYBACK_STOP' in text, text[-800:])
    check('log: the file has GStreamer lines', any(w in text for w in ('INFO', 'FIXME', 'WARN')), text[-800:])
    gst_on_stderr = [line for line in run.lines if ' INFO ' in line or ' FIXME ' in line]
    check('log: no GStreamer debug lines on stderr', not gst_on_stderr, repr(gst_on_stderr[:2]))
    # 10037: -G <dir> (picture subtitles; the decoders have their own unit
    # test, the CI has no subsink): the directory is made and emptied, a
    # relative one is refused
    gdir = os.path.join(tmp, 'gsub')
    os.makedirs(gdir, exist_ok=True)
    stale = os.path.join(gdir, '0_1000_0.png')
    open(stale, 'wb').close()
    print('-G <dir> -W 1920x1080: local MP4 file')
    run = Run([os.path.join(MEDIA, 'a.mp4'), '-G', gdir, '-W', '1920x1080'] + SYNC_SINKS, timeout=60,
              commands=[(2, 'q')])
    common_checks('gsub', run, expect_eos=False)
    check('gsub: a file of a player before is gone', not os.path.exists(stale), repr(os.listdir(gdir)))
    run = Run([os.path.join(MEDIA, 'a.mp4'), '-G', 'relative/dir'] + SYNC_SINKS, timeout=20)
    check('gsub: a relative -G is refused (exit code 1)', run.returncode == 1, 'rc=%r' % run.returncode)


def test_last_lines(tmp):
    # 10032: the last lines (start summary, messages without the J answers,
    # status every 5 s) in a file at the end; -L LOG_TIME:2 is taken
    last = os.path.join(tmp, 'last.log')
    print('last lines: local MP4 file, -L LOG_TIME:2')
    run = Run([os.path.join(MEDIA, 'a.mp4'), '-L', 'LOG_TIME:2'] + SYNC_SINKS, env={'GSTPLAYER2_LAST_LOG': last},
              timeout=60, commands=[(1, 'j'), (1, 'q')])
    common_checks('last', run)
    text = open(last, encoding='utf-8', errors='replace').read() if os.path.exists(last) else ''
    check('last: the file is written at the end', text.startswith('gstplayer2: the last'), text[:200])
    check('last: start summary', 'start: gstplayer2 %d' % VERSION in text, text[:600])
    check('last: the messages', 'PLAYBACK_PLAY' in text and 'PLAYBACK_STOP' in text,
          'PLAY %s STOP %s\n%s' % ('PLAYBACK_PLAY' in text, 'PLAYBACK_STOP' in text, text[-3000:]))
    check('last: no J answers', '{"J"' not in text, text[-800:])
    check('last: a status line', 'status: position' in text, text[-800:])
    check('last: LOG_TIME is no level (no GStreamer lines on stderr)',
          not [line for line in run.lines if ' INFO ' in line or ' WARN ' in line], repr(run.lines[:3]))


def test_cenc(tmp):
    # 10028: --key kid:key, the decryptor of the player; software decoders
    # behind it (SYNC_SINKS take only raw video / audio), so a wrong key
    # would not decode
    enc = os.path.join(MEDIA, 'enc.mp4')
    print('CENC MP4 with --key')
    run = Run([enc, '--key', 'ffeeddccbbaa99887766554433221100:a0b1c2d3e4f5061728394a5b6c7d8e9f'] + SYNC_SINKS,
              timeout=60)
    missing = [line for line in run.lines if 'GST_MISSING_PLUGIN' in line]
    check('cenc-key: the decryptor is plugged (no missing plugin)', not missing, repr(missing[:2]))
    noinfo = any('without encryption info' in w.get('msg', '') for w in run.events('GST_WARNING'))
    if noinfo:
        # qtdemux before 1.28 gives no sample info (IV, subsamples) for this
        # ffmpeg file: nobody can decrypt it there - the decryptor says so;
        # the decryption itself is checked on GStreamer 1.28 (receiver)
        print('  [note] qtdemux of this GStreamer gives no CENC sample info: decryption not checked here')
    else:
        common_checks('cenc-key', run)
        lengths = [e.get('length', 0) for e in run.events('PLAYBACK_LENGTH')]
        check('cenc-key: duration reported', any(3.5 < length < 4.5 for length in lengths), repr(lengths))
    print('CENC MP4 without a key: an error, no hang')
    run = Run([enc] + SYNC_SINKS, timeout=60)
    check('cenc-nokey: GST_ERROR', bool(run.events('GST_ERROR')), run.dump())
    check('cenc-nokey: ends by itself', not run.timed_out)
    print('--key with an invalid value')
    run = Run([enc, '--key', 'nothex'] + SINKS, timeout=20)
    check('cenc-badarg: "Invalid --key value"', any('Invalid --key value' in line for line in run.lines) or
          run.returncode != 0, run.dump())


def test_hls_cenc(tmp, base):
    # 10033: keys in the HLS playlist (exteplayer3's SAMPLE-AES URIs): the
    # player takes them and plays the playlists through its proxy without
    # the KEY lines; the fragments come straight from the server
    for name, path, key_file in (('hls-cenc-file', 'hlscenc/file.m3u8', True),
                                 ('hls-cenc-kid', 'hlscenc/kid.m3u8', False),
                                 ('hls-cenc-master', 'hlscenc/master.m3u8', True)):
        print('HLS CENC: %s' % path)
        with REQUESTS_LOCK:
            del REQUESTS[:]
        run = Run(['%s/%s' % (base, path)] + SYNC_SINKS, timeout=60)
        with REQUESTS_LOCK:
            paths = [p for p, _ in REQUESTS]
        check('%s: no crash' % name, run.returncode is not None and run.returncode >= 0, run.dump())
        check('%s: ends by itself' % name, not run.timed_out, run.dump())
        missing = [line for line in run.lines if 'GST_MISSING_PLUGIN' in line]
        check('%s: the decryptor is plugged (no missing plugin)' % name, not missing, repr(missing[:2]))
        check('%s: fragments read from the server' % name, len([p for p in paths if p.startswith('/hlscenc/seg_')]) >= 2, repr(paths[:12]))
        if key_file:
            check('%s: the key file fetched' % name, '/hlscenc/cenc.key' in paths, repr(paths[:12]))
        noinfo = any('without encryption info' in w.get('msg', '') for w in run.events('GST_WARNING'))
        if noinfo:
            # qtdemux before 1.28: no CENC sample info, the play stops at the
            # first fragment (as test_cenc); the receiver checks the rest
            print('  [note] qtdemux of this GStreamer gives no CENC sample info: playback not checked here')
            continue
        lengths = [e.get('length', 0) for e in run.events('PLAYBACK_LENGTH')]
        check('%s: duration reported' % name, any(3.0 < length < 5.0 for length in lengths),
              repr(lengths) + '\n' + run.dump())


def test_mpd_in_query(tmp, base):
    print('HLS URL with ".mpd" in the query (must not use the DASH pipeline)')
    run = Run(['%s/hls/index.m3u8?src=file.mpd' % base] + SINKS, timeout=60)
    common_checks('hls-mpd-query', run)


def main():
    tmp = tempfile.mkdtemp(prefix='gst2ci-')
    server, base = start_server()
    print('player: %s\nserver: %s\n' % (PLAYER, base))
    test_local_file(tmp)
    test_escaped_file_name(tmp)
    test_ifd_missing_error(tmp)
    test_ifd_growing_file(tmp)
    test_ifd_throughput(tmp)
    test_http(tmp, base, 'progressive', 'a.mp4', '', None)
    test_http(tmp, base, 'hls', 'hls/index.m3u8', 'hls/', '.ts')
    test_http(tmp, base, 'dash', 'dash/manifest.mpd', 'dash/', '.m4s')
    test_dash_variants(tmp, base)
    test_dash_multi(tmp, base)
    test_dash_switch(tmp, base)
    test_two_audio_ts(tmp)
    test_hdmv_audio(tmp)
    test_stdin_eof(tmp)
    test_live_reconnect(tmp, base)
    test_fake_range(tmp, base)
    test_chapters(tmp)
    test_radio_title(tmp)
    test_mpd_in_query(tmp, base)
    test_playbin3(tmp, base)
    test_controls(tmp, base)
    test_commands(tmp, base)
    test_cenc(tmp)
    test_hls_cenc(tmp, base)
    test_log(tmp)
    test_last_lines(tmp)
    test_tracks_local(tmp)
    test_tracks_dash(tmp, base)
    test_tracks_ifd_live_mkv(tmp)
    test_separate_audio(tmp, base)
    server.shutdown()
    print('\n%d failed check(s)' % len(FAILED))
    for name in FAILED:
        print('  - ' + name)
    sys.exit(1 if FAILED else 0)


if __name__ == '__main__':
    main()
