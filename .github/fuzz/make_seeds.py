#!/usr/bin/env python3
"""Seed corpora for the harnesses in .github/fuzz.

    make_seeds.py OUTDIR [MEDIADIR]

OUTDIR/<target>/ gets hand-made inputs (the vectors of .github/ci/test_*.c)
and, when MEDIADIR holds the files the workflow made with ffmpeg, pieces of
real streams in the input format of each harness.
"""
import os
import struct
import sys


def put(out, target, name, data):
    d = os.path.join(out, target)
    os.makedirs(d, exist_ok=True)
    with open(os.path.join(d, name), "wb") as f:
        f.write(bytes(data))


def media(mdir, name, limit=None):
    if not mdir:
        return None
    p = os.path.join(mdir, name)
    if not os.path.exists(p):
        return None
    with open(p, "rb") as f:
        return f.read(limit) if limit else f.read()


def rec(data, op=0):
    return struct.pack(">HB", len(data), op) + bytes(data)


# ---- gsubdec (from .github/ci/test_gsubdec.c) ----
PGS = [
    0x16, 0x00, 19,
    0x07, 0x80, 0x04, 0x38, 0x10, 0x00, 0x01, 0x80, 0x00, 0x00, 0x01,
    0x00, 0x01, 0x00, 0x00, 0x00, 100, 0x03, 0x84,
    0x14, 0x00, 7,
    0x00, 0x00, 0x01, 235, 128, 128, 255,
    0x15, 0x00, 25,
    0x00, 0x01, 0x00, 0xC0, 0x00, 0x00, 18, 0x00, 0x04, 0x00, 0x02,
    0x00, 0x84, 0x01, 0x00, 0x00,
    0x00, 0x02, 0x01, 0x01, 0x00, 0x00,
    0x00, 0x00, 0x00,
    0x80, 0x00, 0x00,
]
PGS_CLEAR = [
    0x16, 0x00, 11,
    0x07, 0x80, 0x04, 0x38, 0x10, 0x00, 0x02, 0x00, 0x00, 0x00, 0x00,
    0x80, 0x00, 0x00,
]
DVB = [
    0x20, 0x00,
    0x0f, 0x10, 0x00, 0x01, 0x00, 8,
    0x05, 0x08, 0x00, 0x00, 0x00, 50, 0x01, 0xf4,
    0x0f, 0x11, 0x00, 0x01, 0x00, 16,
    0x00, 0x00, 0x00, 0x08, 0x00, 0x02, 0x48, 0x00, 0x00, 0x00,
    0x00, 0x01, 0x00, 0x00, 0x00, 0x00,
    0x0f, 0x12, 0x00, 0x01, 0x00, 8,
    0x00, 0x00, 0x01, 0x41, 235, 128, 128, 0,
    0x0f, 0x13, 0x00, 0x01, 0x00, 14,
    0x00, 0x01, 0x00, 0x00, 7, 0x00, 0x00,
    0x11, 0x11, 0x11, 0x11, 0x11, 0x00, 0xf0,
    0x0f, 0x80, 0x00, 0x01, 0x00, 0,
    0xff,
]
DVD = [
    0x00, 36, 0x00, 6,
    0x11, 0x11,
    0x00, 0x00, 0x00, 30,
    0x03, 0x00, 0x10,
    0x04, 0x00, 0xF0,
    0x05, 0x00, 0xA0, 0x0D, 0x01, 0x40, 0x15,
    0x06, 0x00, 0x04, 0x00, 0x05,
    0x01, 0xFF,
    0x00, 100, 0x00, 30,
    0x02, 0xFF,
]
CLUT = b"".join(struct.pack(">I", 0x00EB8080 if i == 1 else 0x00108080) for i in range(16))

# ---- mkvflags (from .github/ci/test_mkvflags.c) ----
MKV = [
    0x1A, 0x45, 0xDF, 0xA3, 0x84, 0x42, 0x86, 0x81, 0x01,
    0x18, 0x53, 0x80, 0x67, 0x01, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF,
    0x15, 0x49, 0xA9, 0x66, 0x83, 0x2A, 0xD7, 0xB1,
    0x16, 0x54, 0xAE, 0x6B, 0x80 | 36,
    0xAE, 0x86, 0xD7, 0x81, 0x01, 0x83, 0x81, 0x01,
    0xAE, 0x86, 0xD7, 0x81, 0x02, 0x83, 0x81, 0x11,
    0xAE, 0x8A, 0xD7, 0x81, 0x03, 0x83, 0x81, 0x11, 0x55, 0xAA, 0x81, 0x01,
    0xAE, 0x86, 0xD7, 0x81, 0x04, 0x83, 0x81, 0x02,
    0x1F, 0x43, 0xB6, 0x75, 0x80,
]


def odd_parity(b):
    b &= 0x7F
    return b | (0x80 if bin(b).count("1") % 2 == 0 else 0)


def pairs608(text):
    """RCL, the text, EOC (CC1) with parity bits"""
    out = [0x94, 0x20, 0x94, 0x20, 0x91, 0x40]  # RCL x2, PAC row 1
    t = text.encode()
    if len(t) % 2:
        t += b" "
    for c in t:
        out.append(odd_parity(c))
    out += [0x94, 0x2F, 0x94, 0x2F]  # EOC
    return out


def cc_data(pairs):
    out = []
    for i in range(0, len(pairs), 2):
        out += [0xFC, pairs[i], pairs[i + 1]]
    return out


def ga94(pairs):
    cc = cc_data(pairs)
    count = len(cc) // 3
    payload = [0xB5, 0x00, 0x31] + list(b"GA94") + [0x03, 0x40 | count, 0xFF] + cc + [0xFF]
    return [0x04, len(payload)] + payload + [0x80]


def main():
    out = sys.argv[1]
    mdir = sys.argv[2] if len(sys.argv) > 2 else None

    # gsubdec: [codec] [flags] [clut] records
    put(out, "gsubdec", "pgs", [0, 0] + list(rec(PGS)) + list(rec(PGS_CLEAR)))
    put(out, "gsubdec", "dvb", [1, 0] + list(rec(DVB)))
    put(out, "gsubdec", "dvd", [2, 1] + list(CLUT) + list(rec(DVD[:10])) + list(rec(DVD[10:], 2)))
    put(out, "gsubdec", "dvd480", [2, 3] + list(CLUT) + list(rec(DVD)))
    pgs_ts = media(mdir, "pgs.bin")
    if pgs_ts:
        put(out, "gsubdec", "pgs_media", [0, 0] + list(rec(pgs_ts[:4000])))

    # mkvflags: [max] file
    put(out, "mkvflags", "test", [8] + MKV)
    m = media(mdir, "subs.mkv", 8192)
    if m:
        put(out, "mkvflags", "subs_mkv", [8] + list(m))

    # cea608: [type] [max] [text size] payload
    p = pairs608("Hello, world")
    put(out, "cea608", "raw", [0, 64, 0] + p)
    put(out, "cea608", "s334", [1, 64, 0] + sum(([0x80, p[i], p[i + 1]] for i in range(0, len(p), 2)), []))
    put(out, "cea608", "708", [2, 64, 0] + cc_data(p))
    cc = cc_data(p)
    cdp = [0x96, 0x69, 0, 0x4F, 0x43, 0x00, 0x01, 0x72, 0xE0 | (len(cc) // 3)] + cc + [0x74, 0x00, 0x01, 0x00]
    cdp[2] = len(cdp)
    put(out, "cea608", "cdp", [3, 64, 0] + cdp)
    put(out, "cea608", "small_text", [0, 64, 7] + p)
    # roll-up, backspace, mid-row, special / extended characters
    ru = [0x94, 0x25, 0x94, 0x2D, 0x94, 0x70, 0xC1, 0xC2, 0x94, 0x21, 0x91, 0x37, 0x92, 0x2F, 0x13, 0x3F,
          0x91, 0x20, 0x94, 0x2D, 0x94, 0x29, 0xC1, 0xC2]
    put(out, "cea608", "rollup", [0, 128, 0] + ru)

    # closedcaptions: [codec] [nal length size] access unit
    sei = ga94(p)
    put(out, "closedcaptions", "h264_annexb", [0, 0] + [0, 0, 0, 1, 0x09, 0xF0, 0, 0, 1, 0x06] + sei
        + [0, 0, 1, 0x65, 0x88, 0x84])
    nal = [0x06] + sei
    put(out, "closedcaptions", "h264_len4", [0, 4] + list(struct.pack(">I", len(nal))) + nal)
    put(out, "closedcaptions", "hevc_annexb", [1, 0] + [0, 0, 1, 0x4E, 0x01] + sei)
    hdr = [0x89, 24] + [0x11] * 24 + [0x90, 4, 0, 1, 0, 1, 0x93, 1, 18, 0x80]
    put(out, "closedcaptions", "hevc_hdr", [1, 0] + [0, 0, 1, 0x4E, 0x01] + hdr)
    # DV RPU: 0x19, rpu_type 2, format 0, profile 1, level 0, seq info present ...
    rpu = [0x19, 0x08, 0x00, 0x10, 0x09, 0x40, 0x40, 0xF0, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00]
    put(out, "closedcaptions", "hevc_rpu", [1, 0] + [0, 0, 1, 0x7C, 0x01] + rpu)
    put(out, "closedcaptions", "hevc_rpu_len2", [1, 2] + list(struct.pack(">H", len(rpu) + 2)) + [0x7C, 0x01] + rpu)

    # audioinfo: raw frames
    for name in ("a.eac3", "a.ac3", "a.dts", "a71.eac3", "a.thd"):
        d = media(mdir, name, 16384)
        if d:
            put(out, "audioinfo", name.replace(".", "_"), d)
    put(out, "audioinfo", "dts_sync", [0x7F, 0xFE, 0x80, 0x01] + [0] * 60
        + [0x64, 0x58, 0x20, 0x25] + [0] * 60 + [0x41, 0xA2, 0x95, 0x47] + [0] * 32)
    put(out, "audioinfo", "eac3_sync", [0x0B, 0x77, 0x00, 0x3F, 0x3F, 0x00] + [0] * 120
        + [0x0B, 0x77, 0x08, 0x3F, 0x3F, 0x00] + [0] * 120)

    # cencmoov: [chunk] [sel] file; up to the end of the moov
    for name in ("enc_flat.mp4",):
        d = media(mdir, name)
        if not d:
            continue
        pos = 0
        end = None
        while pos + 8 <= len(d):
            size, typ = struct.unpack(">I4s", d[pos:pos + 8])
            if size < 8:
                break
            if typ == b"moov":
                end = pos + size
                break
            pos += size
        if end is None:
            continue
        head = d[:end + 64]
        put(out, "cencmoov", "cenc", [0x3F, 0] + list(head))
        put(out, "cencmoov", "cenc_small_chunks", [0x00, 5] + list(head))
        cbcs = head.replace(b"schm\x00\x00\x00\x00cenc", b"schm\x00\x00\x00\x00cbcs")
        put(out, "cencmoov", "cbcs", [0x3F, 2] + list(cbcs))
        nosenc = head.replace(b"senc", b"free")
        put(out, "cencmoov", "saiz_saio", [0x3F, 4] + list(nosenc))

    # cencdec: [flags] ...
    iv = list(range(16))
    sample = list(range(256)) * 2
    put(out, "cencdec", "ctr_whole", [0x00, 0x00] + iv + [0, 0] + sample)
    subs = [0, 5, 0, 0, 0, 100, 0, 7, 0, 0, 1, 0]
    put(out, "cencdec", "ctr_subs", [0x02, 0x00] + iv + [2, len(subs)] + subs + sample)
    put(out, "cencdec", "cbcs_pattern", [0x03, 0x19] + iv + [2, len(subs)] + subs + sample)
    put(out, "cencdec", "cbcs_whole", [0x01, 0x00] + iv + [0, 0] + sample)
    put(out, "cencdec", "key_hex", [0x80] + list(b"ffeeddccbbaa99887766554433221100:a0b1c2d3e4f5061728394a5b6c7d8e9f"))
    put(out, "cencdec", "key_0x_uuid", [0x80] + list(b"ffeeddcc-bbaa-9988-7766-554433221100:0xa0b1c2d3e4f5061728394a5b6c7d8e9f"))
    put(out, "cencdec", "key_b64", [0x80] + list(b"oLHC0-T1BhcoOUpbbH2Onw"))

    # tshdmv: [parts] TS
    for name, parts in (("bd.m2ts", 0), ("bd.ts", 1)):
        d = media(mdir, name, 192 * 40)
        if d:
            put(out, "tshdmv", name.replace(".", "_"), [parts] + list(d))


if __name__ == "__main__":
    main()
