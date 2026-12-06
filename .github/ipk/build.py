#!/usr/bin/env python3
"""Compile gstplayer2 (and gst-ifdsrc) for the ipks with zig.

zig cc targets an old glibc (GLIBC 2.17 symbols: every receiver image with
GStreamer 1.16 or newer has a newer one) and links against the stubs of
sysroot.py (GStreamer 1.16 / GLib 2.64 exports); GLib API after 2.44 is an
error (GLIB_VERSION_MAX_ALLOWED), as the version guard of the player says.

usage: build.py <armhf|arm64|mipsel> <sysroot dir> <out dir> [--zig ZIG] [--src DIR]
  --src  checkout of the sources to build (default: this repository; the
         workflow builds a release tag with the scripts of master)
out: <out>/gstplayer2, <out>/libgstifdsrc.so
"""
import argparse
import os
import subprocess
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
GLIBC = '2.17'
# the CPUs of the receivers: ARMv7-A with VFPv3-D16 (hard-float; Cortex-A9,
# -A7, -A15, -A53 in 32-bit images), MIPS32 (BMIPS4380/5000, o32
# hard-float), ARMv8-A
TARGET = {
    'armhf': ['-target', 'arm-linux-gnueabihf.' + GLIBC, '-mcpu=generic+v7a+vfp3d16+thumb2'],
    'mipsel': ['-target', 'mipsel-linux-gnueabihf.' + GLIBC, '-mcpu=mips32'],
    'arm64': ['-target', 'aarch64-linux-gnu.' + GLIBC, '-mcpu=generic'],
}
WARN = ['-Wall', '-Werror=implicit-function-declaration', '-Werror=return-type', '-Werror=int-conversion',
        '-Werror=incompatible-pointer-types', '-Werror=format', '-Werror=switch',
        # GLIB_VERSION_MAX_ALLOWED: GLib functions newer than 2.44
        '-Werror=deprecated-declarations']
GLIB_LIMIT = ['-DGLIB_VERSION_MIN_REQUIRED=GLIB_VERSION_2_44', '-DGLIB_VERSION_MAX_ALLOWED=GLIB_VERSION_2_44']


def run(cmd):
    print(' '.join(cmd), flush=True)
    r = subprocess.run(cmd)
    if r.returncode:
        raise SystemExit(r.returncode)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('arch', choices=sorted(TARGET))
    ap.add_argument('sysroot')
    ap.add_argument('out')
    ap.add_argument('--zig', default='zig')
    ap.add_argument('--src', default=ROOT)
    a = ap.parse_args()
    os.makedirs(a.out, exist_ok=True)
    with open(os.path.join(a.sysroot, 'cflags.txt')) as f:
        inc = f.read().split()
    lib = os.path.join(a.sysroot, 'lib')

    def libs(*names):
        return [os.path.join(lib, n) for n in names]

    base = [a.zig, 'cc'] + TARGET[a.arch] + ['-std=gnu17', '-O2', '-g0', '-s', '-fno-omit-frame-pointer',
                                            '-funwind-tables'] + WARN + GLIB_LIMIT + inc
    src = os.path.join(a.src, 'gstplayer2')
    with open(os.path.join(src, 'Makefile')) as f:
        mk = f.read()
    srcs = mk.split('SRCS :=', 1)[1].split('\n', 1)[0].split()
    run(base + ['-I' + src] + [os.path.join(src, s) for s in srcs] +
        libs('libgstpbutils-1.0.so.0', 'libgsttag-1.0.so.0', 'libgstvideo-1.0.so.0', 'libgstbase-1.0.so.0',
             'libgstreamer-1.0.so.0', 'libgio-2.0.so.0', 'libgobject-2.0.so.0', 'libglib-2.0.so.0') +
        ['-o', os.path.join(a.out, 'gstplayer2')])

    # gst-ifdsrc: the GStreamer plugin for ifd:// (files still downloading)
    isrc = os.path.join(a.src, 'gst-ifdsrc')
    with open(os.path.join(isrc, 'configure.ac')) as f:
        ac = f.read()
    ver = ac.split('AC_INIT(', 1)[1].split(')', 1)[0].split(',')[1].strip(' []\n')
    # what configure finds on every glibc system (config.h)
    defs = ['-DVERSION="%s"' % ver, '-DPACKAGE="gst-ifdsrc"', '-DHAVE_UNISTD_H=1', '-DHAVE_SYS_SOCKET_H=1']
    csrc = [os.path.join(isrc, 'src', s) for s in sorted(os.listdir(os.path.join(isrc, 'src'))) if s.endswith('.c')]
    run(base + defs + ['-shared', '-fPIC', '-I' + os.path.join(isrc, 'src')] + csrc +
        libs('libgstbase-1.0.so.0', 'libgstreamer-1.0.so.0', 'libgobject-2.0.so.0', 'libglib-2.0.so.0') +
        ['-o', os.path.join(a.out, 'libgstifdsrc.so')])
    with open(os.path.join(a.out, 'ifdsrc_version.txt'), 'w') as f:
        f.write(ver + '\n')


if __name__ == '__main__':
    sys.exit(main())
