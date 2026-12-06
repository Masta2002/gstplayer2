#!/usr/bin/env python3
"""ELF check and ipks of one architecture.

Checks every file: machine, interpreter, the libraries it needs (only those
of glibc and of GLib/GStreamer, which every Enigma2 image has), the highest
GLIBC_ symbol version (at most MAX_GLIBC). Writes
  gstplayer2_<version>_<label>.ipk   /usr/bin/gstplayer2
  gst-ifdsrc_<version>_<label>.ipk   /usr/lib/gstreamer-1.0/libgstifdsrc.so
and <label>.manifest.txt. The package names are those of the images, so
the packages replace the gstplayer2 / gst-ifdsrc of the image.

usage: package.py <armhf|arm64|mipsel> <build dir> <dist dir> --version N
       [--source URL] [--sysroot DIR]
"""
import argparse
import gzip
import io
import os
import struct
import sys
import tarfile
import time

MAX_GLIBC = (2, 17)
LABEL = {'armhf': 'armv7ahf', 'mipsel': 'mips32el', 'arm64': 'aarch64'}
# Architecture of the control file: "all" for ARM as the exteplayer3 ipks (the
# ARM images name their package architecture after the CPU: cortexa15hf-neon-
# vfpv4, cortexa9hf-neon, armv7ahf-neon, ...), mips32el for MIPS, aarch64
# for the 64-bit images
IPK_ARCH = {'armhf': 'all', 'mipsel': 'mips32el', 'arm64': 'aarch64'}
MACHINE = {'armhf': 40, 'mipsel': 8, 'arm64': 183}
INTERP = {'armhf': '/lib/ld-linux-armhf.so.3', 'mipsel': '/lib/ld.so.1', 'arm64': '/lib/ld-linux-aarch64.so.1'}
ALLOWED = {'libc.so.6', 'libm.so.6', 'libpthread.so.0', 'libdl.so.2', 'librt.so.1',
           'libglib-2.0.so.0', 'libgobject-2.0.so.0', 'libgio-2.0.so.0', 'libgstreamer-1.0.so.0',
           'libgstbase-1.0.so.0', 'libgstpbutils-1.0.so.0', 'libgsttag-1.0.so.0', 'libgstvideo-1.0.so.0',
           'ld-linux-armhf.so.3', 'ld.so.1', 'ld-linux-aarch64.so.1'}


def elf_info(path):
    with open(path, 'rb') as f:
        d = f.read()
    if d[:4] != b'\x7fELF':
        raise SystemExit('%s: not ELF' % path)
    is64 = d[4] == 2
    e = '<' if d[5] == 1 else '>'
    if is64:
        machine, = struct.unpack_from(e + 'H', d, 0x12)
        phoff, shoff = struct.unpack_from(e + 'QQ', d, 0x20)
        flags, = struct.unpack_from(e + 'I', d, 0x30)
        phentsize, phnum, shentsize, shnum = struct.unpack_from(e + 'HHHH', d, 0x36)
    else:
        machine, = struct.unpack_from(e + 'H', d, 0x12)
        phoff, shoff, flags = struct.unpack_from(e + 'III', d, 0x1C)
        phentsize, phnum, shentsize, shnum = struct.unpack_from(e + 'HHHH', d, 0x2A)
    interp = None
    for i in range(phnum):
        o = phoff + i * phentsize
        if is64:
            typ, _, off, _, _, size = struct.unpack_from(e + 'IIQQQQ', d, o)
        else:
            typ, off, _, _, size = struct.unpack_from(e + 'IIIII', d, o)
        if typ == 3:
            interp = d[off:off + size].rstrip(b'\0').decode()
    secs = []
    for i in range(shnum):
        o = shoff + i * shentsize
        if is64:
            _, typ, _, _, off, size, link, info, _, entsize = struct.unpack_from(e + 'IIQQQQIIQQ', d, o)
        else:
            _, typ, _, _, off, size, link, info, _, entsize = struct.unpack_from(e + 'IIIIIIIIII', d, o)
        secs.append((typ, off, size, link, info))

    def cstr(base, i):
        return d[base + i:d.index(b'\0', base + i)].decode()
    needed = []
    versions = set()
    for typ, off, size, link, info in secs:
        if typ == 6:  # SHT_DYNAMIC
            stroff = secs[link][1]
            step = 16 if is64 else 8
            for o in range(off, off + size, step):
                tag, val = struct.unpack_from(e + ('qQ' if is64 else 'iI'), d, o)
                if tag == 1:
                    needed.append(cstr(stroff, val))
        elif typ == 0x6ffffffe:  # SHT_GNU_verneed
            stroff = secs[link][1]
            o = off
            for _ in range(info):
                _, cnt, _, aux, nxt = struct.unpack_from(e + 'HHIII', d, o)
                a = o + aux
                for _ in range(cnt):
                    _, _, _, name, anext = struct.unpack_from(e + 'IHHII', d, a)
                    versions.add(cstr(stroff, name))
                    a += anext
                o += nxt
                if not nxt:
                    break
    glibc = sorted(tuple(int(x) for x in v[6:].split('.')) for v in versions if v.startswith('GLIBC_2'))
    return {'machine': machine, 'flags': flags, 'interp': interp, 'needed': needed,
            'glibc': glibc[-1] if glibc else None}


def check(arch, path, shared):
    i = elf_info(path)
    errors = []
    if i['machine'] != MACHINE[arch]:
        errors.append('machine %d, expected %d' % (i['machine'], MACHINE[arch]))
    if not shared and i['interp'] != INTERP[arch]:
        errors.append('interpreter %s, expected %s' % (i['interp'], INTERP[arch]))
    bad = [n for n in i['needed'] if n not in ALLOWED]
    if bad:
        errors.append('needs libraries an image may not have: %s' % ' '.join(bad))
    if i['glibc'] and i['glibc'] > MAX_GLIBC:
        errors.append('needs GLIBC_%s (limit %s)' % ('.'.join(map(str, i['glibc'])), '.'.join(map(str, MAX_GLIBC))))
    if arch == 'armhf' and not i['flags'] & 0x400:
        errors.append('not hard-float (EF_ARM_ABI_FLOAT_HARD missing)')
    return i, errors


def tar_gz(files):
    """files: [(path in archive, bytes or None for a directory, mode)]"""
    raw = io.BytesIO()
    now = int(time.time())
    with tarfile.open(fileobj=raw, mode='w', format=tarfile.GNU_FORMAT) as t:
        for name, data, mode in files:
            ti = tarfile.TarInfo(name)
            ti.mtime = now
            ti.uid = ti.gid = 0
            ti.uname = ti.gname = 'root'
            ti.mode = mode
            if data is None:
                ti.type = tarfile.DIRTYPE
                t.addfile(ti)
            else:
                ti.size = len(data)
                t.addfile(ti, io.BytesIO(data))
    return gzip.compress(raw.getvalue(), mtime=now)


def ar(members):
    out = [b'!<arch>\n']
    for name, data in members:
        hdr = '%-16s%-12d%-6d%-6d%-8s%-10d`\n' % (name, int(time.time()), 0, 0, '100644', len(data))
        out.append(hdr.encode())
        out.append(data)
        if len(data) & 1:
            out.append(b'\n')
    return b''.join(out)


def ipk(path, control, payload):
    dirs = set()
    for name, _, _ in payload:
        parts = name.strip('./').split('/')[:-1]
        for n in range(1, len(parts) + 1):
            dirs.add('./' + '/'.join(parts[:n]) + '/')
    data = [('./', None, 0o755)] + [(d, None, 0o755) for d in sorted(dirs)] + payload
    members = [('debian-binary', b'2.0\n'),
               ('control.tar.gz', tar_gz([('./', None, 0o755), ('./control', control.encode(), 0o644)])),
               ('data.tar.gz', tar_gz(data))]
    with open(path, 'wb') as f:
        f.write(ar(members))


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('arch', choices=sorted(LABEL))
    ap.add_argument('build')
    ap.add_argument('dist')
    ap.add_argument('--version', required=True)
    ap.add_argument('--source', default='https://github.com/Masta2002/gstplayer2')
    ap.add_argument('--sysroot')
    a = ap.parse_args()
    os.makedirs(a.dist, exist_ok=True)
    label = LABEL[a.arch]
    with open(os.path.join(a.build, 'ifdsrc_version.txt')) as f:
        ifd_version = f.read().strip()
    manifest = []
    rc = 0
    for fn, shared in (('gstplayer2', False), ('libgstifdsrc.so', True)):
        info, errors = check(a.arch, os.path.join(a.build, fn), shared)
        manifest.append('%s: interpreter %s, highest GLIBC_%s, needs %s' % (
            fn, info['interp'] or '-', '.'.join(map(str, info['glibc'] or ())) or '-', ' '.join(info['needed'])))
        for err in errors:
            manifest.append('  ERROR: ' + err)
            print('::error::%s %s: %s' % (label, fn, err))
            rc = 1
    if a.sysroot:
        with open(os.path.join(a.sysroot, 'versions.txt')) as f:
            manifest.append('linked against (stubs of):')
            manifest += ['  ' + line for line in f.read().splitlines()]
    glibc = '.'.join(map(str, MAX_GLIBC))
    common = ('Section: multimedia\nPriority: optional\nMaintainer: %s\nLicense: %%s\n'
              'Architecture: %s\nSource: %s\n') % (a.source, IPK_ARCH[a.arch], a.source)
    with open(os.path.join(a.build, 'gstplayer2'), 'rb') as f:
        player = f.read()
    ipk(os.path.join(a.dist, 'gstplayer2_%s_%s.ipk' % (a.version, label)),
        'Package: gstplayer2\nVersion: %s\n' % a.version +
        'Description: gstplayer2 - GStreamer media player for E2iPlayer and ServiceApp\n'
        ' Command line media player on top of the GStreamer 1.x of the image (1.16 or newer):\n'
        ' the front end sends commands on stdin and reads JSON lines on stderr.\n' +
        common % 'GPL-2.0-or-later' +
        'Depends: libc6 (>= %s), gstreamer1.0 (>= 1.16), libglib-2.0-0, libgstpbutils-1.0-0, '
        'libgsttag-1.0-0, libgstvideo-1.0-0\n' % glibc +
        'Recommends: gst-ifdsrc, gstreamer1.0-plugin-subsink\n',
        [('./usr/bin/gstplayer2', player, 0o755)])
    with open(os.path.join(a.build, 'libgstifdsrc.so'), 'rb') as f:
        plugin = f.read()
    ipk(os.path.join(a.dist, 'gst-ifdsrc_%s_%s.ipk' % (ifd_version, label)),
        'Package: gst-ifdsrc\nVersion: %s\n' % ifd_version +
        'Description: gst-ifdsrc - GStreamer source for files still being downloaded (ifd://)\n'
        ' Used by E2iPlayer to play a file while its download is running.\n' +
        common % 'LGPL-2.0-or-later' +
        'Depends: libc6 (>= %s), gstreamer1.0 (>= 1.16), libglib-2.0-0\n' % glibc,
        [('./usr/lib/gstreamer-1.0/libgstifdsrc.so', plugin, 0o755)])
    with open(os.path.join(a.dist, '%s.manifest.txt' % label), 'w') as f:
        f.write('\n'.join(manifest) + '\n')
    print('\n'.join(manifest))
    return rc


if __name__ == '__main__':
    sys.exit(main())
