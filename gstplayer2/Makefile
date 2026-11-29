# gstplayer2 - plain make, as the OE recipe (oe_runmake) and the CI build it
#   make                      build ./gstplayer2
#   make install DESTDIR=...  install to $(DESTDIR)$(bindir)/gstplayer2
#   make PROG=gstplayer2-asan CFLAGS=... another build next to it (CI: ASan)
# CC, CFLAGS, CPPFLAGS, LDFLAGS and PKG_CONFIG come from the environment
# (the OE cross toolchain sets them), WARNFLAGS adds the warnings of the CI.

PKG_CONFIG ?= pkg-config
prefix     ?= /usr
bindir     ?= $(prefix)/bin

GST_PKGS   := gstreamer-1.0 gstreamer-pbutils-1.0 gstreamer-video-1.0
GST_CFLAGS := $(shell $(PKG_CONFIG) --cflags $(GST_PKGS))
GST_LIBS   := $(shell $(PKG_CONFIG) --libs $(GST_PKGS))

PROG       ?= gstplayer2

SRCS := gstplayer.c gst-backend.c cea608.c
HDRS := gst-backend.h tracks.h closedcaptions.h cea608.h

all: $(PROG)

$(PROG): $(SRCS) $(HDRS)
	$(CC) $(CPPFLAGS) $(CFLAGS) $(WARNFLAGS) -I. $(GST_CFLAGS) $(SRCS) -o $@ $(LDFLAGS) $(GST_LIBS)

install: $(PROG)
	install -d $(DESTDIR)$(bindir)
	install -m 0755 $(PROG) $(DESTDIR)$(bindir)/gstplayer2

clean:
	rm -f gstplayer2 gstplayer2-asan

.PHONY: all install clean
