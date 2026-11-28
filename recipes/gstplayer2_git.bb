SUMMARY = "gstplayer2 - GStreamer media player for E2iPlayer and ServiceApp"
DESCRIPTION = "Command line media player on top of GStreamer 1.x: the front end (E2iPlayer, ServiceApp) \
sends commands on stdin and reads JSON lines on stderr; picture and sound go to the receiver's decoders \
through the GStreamer sinks of the image."
HOMEPAGE = "https://github.com/oe-mirrors/gstplayer2"
SECTION = "multimedia"
LICENSE = "GPL-2.0-or-later"
LIC_FILES_CHKSUM = "file://LICENSE;md5=b234ee4d69f5fce4486a80fdaf4a4263"

DEPENDS = "gstreamer1.0 gstreamer1.0-plugins-base"
# ifd:// (files still being downloaded) and the subtitle sink of -e
RRECOMMENDS:${PN} = "gst-ifdsrc gstreamer1.0-plugin-subsink"

inherit gitpkgv pkgconfig

SRCREV = "${AUTOREV}"

# The version of the package is the version of the player: the "version" of
# its GSTPLAYER_EXTENDED line ("int ver = <n>;" after "#else" of the
# GST_VERSION_MAJOR block in gstplayer2/gstplayer.c), read when the package is
# made (as GITPKGV, the source is there then), with the same rule as the
# release workflow, so a new version needs no change here. While the recipe is
# parsed the source is not there yet: 0.
def gstplayer2_version(d):
    import os
    import re
    try:
        with open(os.path.join(d.getVar('S'), 'gstplayer2', 'gstplayer.c'), encoding='utf-8', errors='replace') as f:
            src = f.read()
    except OSError:
        return '0'
    m = re.search(r'^#else\s*\n\s*int ver = (\d+);', src, re.M)
    return m.group(1) if m else '0'

GSTPLAYER2_VERSION = "${@gstplayer2_version(d)}"
# not part of the task signatures (it differs between parsing and packaging)
GSTPLAYER2_VERSION[vardepvalue] = ""

PV = "git${SRCPV}"
PKGV = "${GSTPLAYER2_VERSION}+git${GITPKGV}"

SRC_URI = "git://github.com/oe-mirrors/gstplayer2.git;protocol=https;branch=master"

# the Makefile takes CC, CFLAGS, LDFLAGS and PKG_CONFIG of the toolchain
EXTRA_OEMAKE = "-C ${S}/gstplayer2 prefix=${prefix} bindir=${bindir}"

do_compile() {
    oe_runmake
}

do_install() {
    oe_runmake install DESTDIR=${D}
}
