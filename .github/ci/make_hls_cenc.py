#!/usr/bin/env python3
"""HLS fMP4 playlists over the fragments of enc.mp4 (CENC, fragmented) as
files of their own (the test server has no Range requests), behind
#EXT-X-KEY:METHOD=SAMPLE-AES as exteplayer3 takes them:
  hlscenc/file.m3u8   key file by URI (cenc.key, the 16 key bytes)
  hlscenc/kid.m3u8    URI="keys://<kid>=<key>"
  hlscenc/master.m3u8 a master playlist over file.m3u8
usage: make_hls_cenc.py <media dir> <kid hex> <key hex>"""
import os
import struct
import sys


def boxes(data):
    pos = 0
    while pos + 8 <= len(data):
        size, kind = struct.unpack('>I4s', data[pos:pos + 8])
        if size == 1:
            size = struct.unpack('>Q', data[pos + 8:pos + 16])[0]
        if size < 8:
            break
        yield kind.decode('latin-1'), pos, size
        pos += size


def main():
    media, kid, key = sys.argv[1:4]
    data = open(os.path.join(media, 'enc.mp4'), 'rb').read()
    init_end = 0
    frags = []
    start = None
    for kind, pos, size in boxes(data):
        if kind in ('ftyp', 'moov'):
            init_end = pos + size
        elif kind == 'moof':
            start = pos
        elif kind == 'mdat' and start is not None:
            frags.append((start, pos + size - start))
            start = None
    if not init_end or not frags:
        raise SystemExit('enc.mp4: no init / fragments')
    out = os.path.join(media, 'hlscenc')
    os.makedirs(out, exist_ok=True)
    with open(os.path.join(out, 'cenc.key'), 'wb') as f:
        f.write(bytes.fromhex(key))
    with open(os.path.join(out, 'init.mp4'), 'wb') as f:
        f.write(data[:init_end])
    for n, (off, length) in enumerate(frags):
        with open(os.path.join(out, 'seg_%d.m4s' % n), 'wb') as f:
            f.write(data[off:off + length])
    dur = 4.0 / len(frags)

    def playlist(name, key_uri):
        lines = ['#EXTM3U', '#EXT-X-VERSION:7', '#EXT-X-TARGETDURATION:%d' % (int(dur) + 1),
                 '#EXT-X-MEDIA-SEQUENCE:0', '#EXT-X-PLAYLIST-TYPE:VOD',
                 '#EXT-X-KEY:METHOD=SAMPLE-AES,URI="%s"' % key_uri,
                 '#EXT-X-MAP:URI="init.mp4"']
        for n in range(len(frags)):
            lines += ['#EXTINF:%.3f,' % dur, 'seg_%d.m4s' % n]
        lines.append('#EXT-X-ENDLIST')
        with open(os.path.join(out, name), 'w') as f:
            f.write('\n'.join(lines) + '\n')

    playlist('file.m3u8', 'cenc.key')
    playlist('kid.m3u8', 'keys://%s=%s' % (kid, key))
    with open(os.path.join(out, 'master.m3u8'), 'w') as f:
        f.write('#EXTM3U\n#EXT-X-VERSION:7\n'
                '#EXT-X-STREAM-INF:BANDWIDTH=500000,RESOLUTION=320x240,CODECS="avc1.640015,mp4a.40.2"\n'
                'file.m3u8\n')
    print('hlscenc: %d fragments, init %d bytes' % (len(frags), init_end))


if __name__ == '__main__':
    main()
