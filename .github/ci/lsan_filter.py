#!/usr/bin/env python3
"""LeakSanitizer reports of the CI test run, only the leaks of gstplayer2's code.

GStreamer and GLib keep memory on purpose until the process ends (type system,
registry, caches), so a plain detect_leaks=1 run is all noise. A leak counts
when it is a direct one (an indirect leak hangs on a block someone else lost,
e.g. the template caps GStreamer caches for a factory) and one of its
allocation frames is in gstplayer2's own sources - not the ones of gst_init()
(GStreamer's own lists, allocated while gstplayer2 calls it).

usage: lsan_filter.py <dir with asan.* log files>
exit 1 when such a leak was found (the reports are printed), else 0.
"""
import glob
import os
import re
import sys

OWN = re.compile(r'gstplayer2/(gstplayer|gst-backend|tracks|closedcaptions|cea608|audioinfo|cencdec|cencmoov|drmprep|position|mkvflags|aes128|log|gsub|gsubdec)\.c:\d+')


def leaks(text):
    """the blocks 'Direct/Indirect leak of ...' with their stack lines"""
    out = []
    cur = None
    for line in text.splitlines():
        if re.match(r'^(Direct|Indirect) leak of ', line):
            cur = [line]
            out.append(cur)
        elif cur is not None:
            if line.strip().startswith('#'):
                cur.append(line)
            elif not line.strip():
                cur = None
    return out


def main():
    found = []
    files = sorted(glob.glob(os.path.join(sys.argv[1], 'asan.*')))
    for f in files:
        with open(f, errors='replace') as fh:
            for block in leaks(fh.read()):
                if not block[0].startswith('Direct') or any(' in gst_init' in line for line in block[1:]):
                    continue
                if any(OWN.search(line) for line in block[1:]):
                    found.append((os.path.basename(f), block))
    print('%d sanitizer log(s), %d leak(s) from gstplayer2 code' % (len(files), len(found)))
    for name, block in found:
        print('---- %s' % name)
        print('\n'.join(block[:16]))
    return 1 if found else 0


if __name__ == '__main__':
    sys.exit(main())
