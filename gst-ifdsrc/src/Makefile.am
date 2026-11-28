# Note: plugindir is set in configure

# libgstifdsrc.so: GStreamer >= 1.14 finds the plugin by its file name
# (gst_plugin_ifdsrc_get_desc), keep the name
plugin_LTLIBRARIES = libgstifdsrc.la

# sources used to compile this plug-in
libgstifdsrc_la_SOURCES = gstifdsrc.c gstifdsrc.h

# compiler and linker flags used to compile this plugin, set in configure.ac
libgstifdsrc_la_CFLAGS = $(GST_CFLAGS)
libgstifdsrc_la_LIBADD = $(GST_LIBS)
libgstifdsrc_la_LDFLAGS = $(GST_PLUGIN_LDFLAGS)
libgstifdsrc_la_LIBTOOLFLAGS = --tag=disable-static

# headers we need but don't want installed
noinst_HEADERS = gstifdsrc.h
