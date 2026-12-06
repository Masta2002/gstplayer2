#!/usr/bin/env python3
"""Build environment of the ipks: the headers of GLib and GStreamer 1.16
and link stubs of their libraries for one architecture.

GStreamer cannot be part of the package: the dvb sinks of the image are
built against the GStreamer of the image, the player must use that one. The
player is linked against stubs that export exactly the symbols of
GStreamer 1.16.3 / GLib 2.64.6 (Ubuntu 20.04), so a binary that needs
anything newer does not link (the oldest GStreamer the player supports is
1.16, see the version guard in backend-internal.h). GLib functions newer
than 2.44 are refused at compile time (GLIB_VERSION_MAX_ALLOWED in
build.py).

Packages: Ubuntu 20.04 (focal, focal-updates, focal-security) of
ports.ubuntu.com (armhf, arm64). The index (InRelease) is checked with gpgv
and the Ubuntu archive key when --keyring is given (the CI does), every
package against the SHA-256 of the index. MIPS (mipsel) has no Ubuntu port:
it takes the headers of armhf (both 32-bit little-endian, glibc; the two
arch-dependent headers are adjusted below) and stubs with the armhf sizes.

usage: sysroot.py <armhf|arm64|mipsel> <out dir> [--keyring FILE] [--cache DIR]
       [--zig ZIG]
out: <out>/include (-I paths in <out>/cflags.txt), <out>/lib (the stubs),
     <out>/versions.txt
"""
import argparse
import hashlib
import io
import lzma
import os
import re
import shutil
import struct
import subprocess
import sys
import tarfile
import tempfile
import urllib.request

MIRROR = 'https://ports.ubuntu.com/ubuntu-ports'
SUITES = ['focal-security', 'focal-updates', 'focal']
PACKAGES = ['libglib2.0-dev', 'libglib2.0-0', 'libgstreamer1.0-dev', 'libgstreamer1.0-0',
            'libgstreamer-plugins-base1.0-dev', 'libgstreamer-plugins-base1.0-0']
# the libraries the player links (the Makefile's pkg-config list)
LIBS = ['libglib-2.0.so.0', 'libgobject-2.0.so.0', 'libgio-2.0.so.0', 'libgstreamer-1.0.so.0',
        'libgstbase-1.0.so.0', 'libgstpbutils-1.0.so.0', 'libgsttag-1.0.so.0', 'libgstvideo-1.0.so.0']
TRIPLET = {'armhf': 'arm-linux-gnueabihf', 'arm64': 'aarch64-linux-gnu'}
ZIG_TARGET = {'armhf': 'arm-linux-gnueabihf', 'arm64': 'aarch64-linux-gnu', 'mipsel': 'mipsel-linux-gnueabihf'}


def fetch(url, cache):
    name = os.path.join(cache, re.sub(r'[^A-Za-z0-9._-]', '_', url.split('://', 1)[1]))
    if not os.path.exists(name):
        with urllib.request.urlopen(url, timeout=120) as r:
            data = r.read()
        with open(name + '.part', 'wb') as f:
            f.write(data)
        os.replace(name + '.part', name)
    with open(name, 'rb') as f:
        return f.read()


def release_index(suite, keyring, cache):
    """sha256 of the files of a suite, from its (verified) InRelease"""
    data = fetch('%s/dists/%s/InRelease' % (MIRROR, suite), cache)
    if keyring:
        with tempfile.NamedTemporaryFile(delete=False) as t:
            t.write(data)
        try:
            subprocess.run(['gpgv', '--keyring', keyring, t.name], check=True, capture_output=True)
        finally:
            os.unlink(t.name)
    sums = {}
    on = False
    for line in data.decode('utf-8', 'replace').splitlines():
        if line.startswith('SHA256:'):
            on = True
        elif on and line.startswith(' '):
            h, _, path = line.split()
            sums[path] = h
        elif on:
            on = False
    return sums


def packages(suite, arch, keyring, cache):
    sums = release_index(suite, keyring, cache)
    path = 'main/binary-%s/Packages.xz' % arch
    raw = fetch('%s/dists/%s/%s' % (MIRROR, suite, path), cache)
    if hashlib.sha256(raw).hexdigest() != sums.get(path):
        raise SystemExit('%s %s: checksum of Packages.xz differs from InRelease' % (suite, arch))
    out = {}
    for stanza in lzma.decompress(raw).decode('utf-8', 'replace').split('\n\n'):
        f = dict(re.findall(r'^([A-Za-z0-9-]+): (.*)$', stanza, re.M))
        if f.get('Package') in PACKAGES:
            out[f['Package']] = f
    return out


def ar_members(data):
    if data[:8] != b'!<arch>\n':
        raise SystemExit('not an ar archive')
    pos = 8
    while pos + 60 <= len(data):
        name = data[pos:pos + 16].decode().strip().rstrip('/')
        size = int(data[pos + 48:pos + 58].decode().strip())
        yield name, data[pos + 60:pos + 60 + size]
        pos += 60 + size + (size & 1)


def unpack_deb(data, dest, want):
    for name, body in ar_members(data):
        if name.startswith('data.tar'):
            with tarfile.open(fileobj=io.BytesIO(body)) as t:
                for m in t.getmembers():
                    n = os.path.normpath(m.name).replace('\\', '/').lstrip('./')
                    if n.startswith('/') or '..' in n.split('/') or not want(n):
                        continue
                    target = os.path.join(dest, n)
                    if m.isdir():
                        os.makedirs(target, exist_ok=True)
                    elif m.isfile():
                        os.makedirs(os.path.dirname(target), exist_ok=True)
                        with t.extractfile(m) as src, open(target, 'wb') as dst:
                            shutil.copyfileobj(src, dst)
                    elif m.issym():
                        # library links (libX.so.0 -> libX.so.0.1600.3): a copy
                        # of the link name is enough, resolved after the loop
                        os.makedirs(os.path.dirname(target), exist_ok=True)
                        with open(target + '.symlink', 'w') as f:
                            f.write(m.linkname)


def elf_exports(path):
    """SONAME and [(name, kind, size)] of the defined global symbols"""
    with open(path, 'rb') as f:
        d = f.read()
    if d[:4] != b'\x7fELF':
        raise SystemExit('%s: not ELF' % path)
    is64 = d[4] == 2
    e = '<' if d[5] == 1 else '>'
    if is64:
        shoff, = struct.unpack_from(e + 'Q', d, 0x28)
        shentsize, shnum = struct.unpack_from(e + 'HH', d, 0x3A)
    else:
        shoff, = struct.unpack_from(e + 'I', d, 0x20)
        shentsize, shnum = struct.unpack_from(e + 'HH', d, 0x2E)
    secs = []
    for i in range(shnum):
        o = shoff + i * shentsize
        if is64:
            _, typ, _, _, off, size, link, _, _, entsize = struct.unpack_from(e + 'IIQQQQIIQQ', d, o)
        else:
            _, typ, _, _, off, size, link, _, _, entsize = struct.unpack_from(e + 'IIIIIIIIII', d, o)
        secs.append((typ, off, size, link, entsize))
    syms = []
    soname = None
    for typ, off, size, link, entsize in secs:
        if typ == 11:  # SHT_DYNSYM
            stroff = secs[link][1]

            def s(i):
                return d[stroff + i:d.index(b'\0', stroff + i)].decode()
            for o in range(off + entsize, off + size, entsize):
                if is64:
                    name, info, _, shndx, _, ssize = struct.unpack_from(e + 'IBBHQQ', d, o)
                else:
                    name, _, ssize, info, _, shndx = struct.unpack_from(e + 'IIIBBH', d, o)
                bind, kind = info >> 4, info & 15
                if shndx == 0 or bind not in (1, 2) or kind not in (1, 2):
                    continue
                syms.append((s(name), 'func' if kind == 2 else 'object', ssize))
        elif typ == 6:  # SHT_DYNAMIC
            stroff = secs[link][1]
            step = 16 if is64 else 8
            for o in range(off, off + size, step):
                tag, val = struct.unpack_from(e + ('qQ' if is64 else 'iI'), d, o)
                if tag == 14:  # DT_SONAME
                    soname = d[stroff + val:d.index(b'\0', stroff + val)].decode()
    return soname, sorted(set(syms))


def make_stub(zig, target, soname, syms, out):
    lines = ['/* link stub of %s: the exported symbols of the reference library */' % soname]
    for name, kind, size in syms:
        if kind == 'func':
            lines.append('void %s(void) {}' % name)
        else:
            lines.append('__attribute__((aligned(8))) char %s[%d];' % (name, max(size, 1)))
    with tempfile.TemporaryDirectory() as t:
        c = os.path.join(t, 'stub.c')
        with open(c, 'w') as f:
            f.write('\n'.join(lines) + '\n')
        subprocess.run([zig, 'cc', '-target', target, '-shared', '-nostdlib', '-fPIC', '-w', '-fno-builtin', '-fno-unwind-tables',
                        '-fno-asynchronous-unwind-tables',
                        '-Wl,-soname,' + soname, '-o', out, c], check=True)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('arch', choices=['armhf', 'arm64', 'mipsel'])
    ap.add_argument('out')
    ap.add_argument('--keyring')
    ap.add_argument('--cache', default=os.path.join(tempfile.gettempdir(), 'gst2-sysroot-cache'))
    ap.add_argument('--zig', default='zig')
    a = ap.parse_args()
    os.makedirs(a.cache, exist_ok=True)
    src = 'armhf' if a.arch == 'mipsel' else a.arch
    tri = TRIPLET[src]
    found = {}
    for suite in SUITES:
        for name, f in packages(suite, src, a.keyring, a.cache).items():
            found.setdefault(name, f)
    missing = [p for p in PACKAGES if p not in found]
    if missing:
        raise SystemExit('not found: %s' % ' '.join(missing))
    shutil.rmtree(a.out, ignore_errors=True)
    raw = os.path.join(a.out, 'raw')
    for name in PACKAGES:
        f = found[name]
        data = fetch('%s/%s' % (MIRROR, f['Filename']), a.cache)
        if hashlib.sha256(data).hexdigest() != f['SHA256']:
            raise SystemExit('%s: checksum differs from the index' % f['Filename'])
        unpack_deb(data, raw, lambda n: n.startswith(('usr/include/', 'usr/lib/%s/' % tri)))
    inc = os.path.join(a.out, 'include')
    lib = os.path.join(a.out, 'lib')
    os.makedirs(lib)
    for d in ('usr/include/glib-2.0', 'usr/include/gio-unix-2.0', 'usr/include/gstreamer-1.0'):
        if os.path.isdir(os.path.join(raw, d)):
            shutil.copytree(os.path.join(raw, d), os.path.join(inc, os.path.basename(d)))
    # the arch-dependent headers: glibconfig.h, gstconfig.h (Debian keeps it
    # in the multiarch directory, older ones in usr/include)
    shutil.copytree(os.path.join(raw, 'usr/lib', tri, 'glib-2.0/include'), os.path.join(inc, 'glib-arch'))
    gstarch = os.path.join(raw, 'usr/lib', tri, 'gstreamer-1.0/include')
    if os.path.isdir(gstarch):
        shutil.copytree(gstarch, os.path.join(inc, 'gst-arch'))
    if a.arch == 'mipsel':
        # MIPS: no unaligned access (gstconfig.h); glibconfig.h of armhf is
        # the same for an ILP32 little-endian glibc target
        for root, _, files in os.walk(inc):
            for fn in files:
                if fn == 'gstconfig.h':
                    p = os.path.join(root, fn)
                    t = open(p, encoding='utf-8').read()
                    t2 = re.sub(r'#define GST_HAVE_UNALIGNED_ACCESS 1', '#define GST_HAVE_UNALIGNED_ACCESS 0', t)
                    open(p, 'w', encoding='utf-8').write(t2)
    flags = ['-I' + os.path.join(inc, 'glib-2.0'), '-I' + os.path.join(inc, 'glib-arch'),
             '-I' + os.path.join(inc, 'gstreamer-1.0')]
    if os.path.isdir(os.path.join(inc, 'gst-arch')):
        flags.insert(2, '-I' + os.path.join(inc, 'gst-arch'))
    with open(os.path.join(a.out, 'cflags.txt'), 'w') as f:
        f.write('\n'.join(flags) + '\n')
    # stubs from the real libraries (file name libX.so.0.<ver>; the link
    # libX.so.0 was written as libX.so.0.symlink)
    libdir = os.path.join(raw, 'usr/lib', tri)
    versions = []
    for so in LIBS:
        real = None
        for fn in sorted(os.listdir(libdir)):
            if fn.startswith(so + '.') and not fn.endswith('.symlink'):
                real = os.path.join(libdir, fn)
        if not real:
            raise SystemExit('%s missing in the packages' % so)
        soname, syms = elf_exports(real)
        make_stub(a.zig, ZIG_TARGET[a.arch], soname, syms, os.path.join(lib, so))
        versions.append('%s %s (%d symbols)' % (so, os.path.basename(real)[len(so) + 1:], len(syms)))
    versions += ['%s %s' % (p, found[p]['Version']) for p in PACKAGES]
    with open(os.path.join(a.out, 'versions.txt'), 'w') as f:
        f.write('\n'.join(versions) + '\n')
    shutil.rmtree(raw)
    print('\n'.join(versions))


if __name__ == '__main__':
    sys.exit(main())
