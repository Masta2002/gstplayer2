#!/usr/bin/env python3
"""Put a ClearKey 'pssh' (version 1, with the KID) into the moov of a
fragmented CENC MP4 from ffmpeg, which writes none. Real streams carry one
(init segment or MPD); qtdemux before 1.28 does not mark a stream without one
as protected and passes the encrypted samples on as clear.

usage: add_pssh.py in.mp4 out.mp4 KID(32 hex digits)
"""
import struct
import sys

CLEARKEY = bytes.fromhex('1077efecc0b24d02ace33c1e52e2fb4b')  # W3C common PSSH


def main():
    src, dst, kid = sys.argv[1], sys.argv[2], bytes.fromhex(sys.argv[3])
    data = open(src, 'rb').read()
    pos = 0
    while pos + 8 <= len(data):
        size, typ = struct.unpack('>I4s', data[pos:pos + 8])
        if typ == b'moov':
            break
        pos += size
    else:
        sys.exit('no moov')
    body = struct.pack('>I', 0x01000000) + CLEARKEY + struct.pack('>I', 1) + kid + struct.pack('>I', 0)
    pssh = struct.pack('>I4s', 8 + len(body), b'pssh') + body
    moov = data[pos:pos + size]
    new_moov = struct.pack('>I4s', size + len(pssh), b'moov') + moov[8:] + pssh
    open(dst, 'wb').write(data[:pos] + new_moov + data[pos + size:])


if __name__ == '__main__':
    main()
