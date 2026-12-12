/*
 * Picture subtitles as exteplayer3 -G: the pages of the selected PGS / DVB /
 * DVD track decoded (gsubdec.c), scaled to the window of the front end
 * (-W, 1280x720), written as PNG files into the -G directory and announced
 * with {"s_a":{"id":..,"s":..,"e":null,"r":[{"x","y","w","h","f"}]}}; a
 * flush (seek, switch) as {"s_f":{"r":0}}. The front end deletes a file once
 * its page is over (ServiceApp), gstplayer2 empties the directory at the
 * start and at the end.
 */
#include <errno.h>
#include <fnmatch.h>
#include <stdio.h>
#include <string.h>
#include <dirent.h>
#include <unistd.h>

#include <gio/gio.h>
#include <glib/gstdio.h>
#include <gst/gst.h>

#include "backend-internal.h"
#include "gsubdec.h"

#define GSUB_DEFAULT_W 1280
#define GSUB_DEFAULT_H 720
#define GSUB_MAX_W 7680
#define GSUB_MAX_H 4320
#define GSUB_FILE_PATTERN "[0-9]*_[0-9]*_[0-9]*.png"

static gchar g_dir[256];
static int g_win_w = GSUB_DEFAULT_W;
static int g_win_h = GSUB_DEFAULT_H;
static GMutex g_lock;
static GsubDec *g_dec;            /* the decoder of the stream that plays */
static gchar *g_dec_stream;       /* its stream-id */
static guint g_dec_clut_version;
static GHashTable *g_cluts;       /* stream-id -> guint32[16] (DVD) */
static guint g_clut_version;
static gint g_video_w, g_video_h; /* for DVD: the picture the coordinates refer to */
static guint g_file_seq;          /* the last number of a file name: never the same name twice */
static gboolean g_untimed_warned;
/* the last s_f (SinkEventProbe) */
static gboolean g_flush_posted;
static guint32 g_flush_seqnum;
static gboolean g_page_since_flush;

typedef struct
{
    int trackId;
} PageCtx;

gboolean GsubEnabled(void)
{
    return '\0' != g_dir[0];
}

/* a directory from the command line: absolute, no "..", only the characters
 * of a plain path (as the log paths) */
static gboolean DirOk(const char *dir)
{
    static const char allowed[] = "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789/._-+";
    size_t n = dir ? strlen(dir) : 0;
    return n >= 2 && n < sizeof(g_dir) - 1 && '/' == dir[0] && !strstr(dir, "/../") &&
           !g_str_has_suffix(dir, "/..") && strspn(dir, allowed) == n;
}

/* the PNG files of this player (and their .tmp while written) */
static void RemoveFiles(void)
{
    DIR *d;
    struct dirent *e;
    if (!GsubEnabled() || !(d = opendir(g_dir)))
    {
        return;
    }
    while ((e = readdir(d)) != NULL)
    {
        g_autofree gchar *base = g_str_has_suffix(e->d_name, ".tmp") ? g_strndup(e->d_name, strlen(e->d_name) - 4)
                                                                    : g_strdup(e->d_name);
        if (0 == fnmatch(GSUB_FILE_PATTERN, base, 0))
        {
            g_autofree gchar *path = g_build_filename(g_dir, e->d_name, NULL);
            (void)g_unlink(path);
        }
    }
    closedir(d);
}

int backend_set_graphic_subtitles(const char *dir, const char *size)
{
    int w = 0, h = 0;
    if (!DirOk(dir))
    {
        return -1;
    }
    if (size && (2 != sscanf(size, "%dx%d", &w, &h) || w < 16 || h < 16 || w > GSUB_MAX_W || h > GSUB_MAX_H))
    {
        return -1;
    }
    g_strlcpy(g_dir, dir, sizeof(g_dir));
    if (size)
    {
        g_win_w = w;
        g_win_h = h;
    }
    (void)g_mkdir_with_parents(g_dir, 0755);
    RemoveFiles();
    return 0;
}

void GsubStop(void)
{
    g_mutex_lock(&g_lock);
    g_clear_pointer(&g_dec, GsubDecFree);
    g_clear_pointer(&g_dec_stream, g_free);
    g_clear_pointer(&g_cluts, g_hash_table_unref);
    g_mutex_unlock(&g_lock);
    RemoveFiles();
}

void GsubSetVideoSize(int w, int h)
{
    g_atomic_int_set(&g_video_w, w);
    g_atomic_int_set(&g_video_h, h);
}

static GsubCodec GsubCodecOf(const GstStructure *s)
{
    const gchar *name = s ? gst_structure_get_name(s) : "";
    if (!strcmp(name, "subpicture/x-pgs")) return GSUB_CODEC_PGS;
    if (!strcmp(name, "subpicture/x-dvb")) return GSUB_CODEC_DVB;
    if (!strcmp(name, "subpicture/x-dvd") || !strcmp(name, "video/x-dvd-subpicture")) return GSUB_CODEC_DVD;
    return GSUB_CODEC_NONE;
}

/* ---- PNG ---- */

static guint32 g_crc_table[256];

static guint32 Crc(guint32 crc, const guint8 *p, gsize n)
{
    gsize i;
    if (!g_crc_table[1])
    {
        guint32 c, k;
        int j;
        for (k = 0; k < 256; ++k)
        {
            c = k;
            for (j = 0; j < 8; ++j)
            {
                c = (c & 1) ? 0xedb88320u ^ (c >> 1) : c >> 1;
            }
            g_crc_table[k] = c;
        }
    }
    for (i = 0; i < n; ++i)
    {
        crc = g_crc_table[(crc ^ p[i]) & 0xff] ^ (crc >> 8);
    }
    return crc;
}

static void PutBE32(guint8 *p, guint32 v)
{
    p[0] = (guint8)(v >> 24);
    p[1] = (guint8)(v >> 16);
    p[2] = (guint8)(v >> 8);
    p[3] = (guint8)v;
}

static gboolean Chunk(FILE *f, const char *type, const guint8 *data, gsize len)
{
    guint8 head[8], tail[4];
    guint32 crc;
    PutBE32(head, (guint32)len);
    memcpy(head + 4, type, 4);
    crc = Crc(0xffffffffu, head + 4, 4);
    crc = Crc(crc, data, len) ^ 0xffffffffu;
    PutBE32(tail, crc);
    return 1 == fwrite(head, 8, 1, f) && (0 == len || 1 == fwrite(data, len, 1, f)) && 1 == fwrite(tail, 4, 1, f);
}

/* zlib through GIO (no zlib headers / link of our own) */
static GByteArray *Deflate(const guint8 *in, gsize len)
{
    g_autoptr(GZlibCompressor) z = g_zlib_compressor_new(G_ZLIB_COMPRESSOR_FORMAT_ZLIB, 3);
    GByteArray *out = g_byte_array_new();
    guint8 buf[32768];
    gsize pos = 0;
    for (;;)
    {
        gsize nr = 0, nw = 0;
        g_autoptr(GError) err = NULL;
        GConverterResult res = g_converter_convert(G_CONVERTER(z), in + pos, len - pos, buf, sizeof(buf),
                                                   G_CONVERTER_INPUT_AT_END, &nr, &nw, &err);
        if (G_CONVERTER_ERROR == res)
        {
            g_byte_array_unref(out);
            return NULL;
        }
        pos += nr;
        g_byte_array_append(out, buf, (guint)nw);
        if (G_CONVERTER_FINISHED == res)
        {
            return out;
        }
    }
}

/* a picture of w x h RGBA: not empty, not more pixels than the largest window */
static gboolean SizeOk(int w, int h)
{
    return w > 0 && h > 0 && (guint64)w * h <= (guint64)GSUB_MAX_W * GSUB_MAX_H;
}

/* RGBA, 8 bit, no filter; written as <path>.tmp and renamed */
static gboolean WritePng(const char *path, const guint8 *rgba, int w, int h)
{
    static const guint8 sig[8] = { 0x89, 'P', 'N', 'G', '\r', '\n', 0x1a, '\n' };
    gsize stride = (gsize)w * 4, rawLen = (stride + 1) * h;
    g_autofree guint8 *raw = NULL;
    g_autofree gchar *tmp = NULL;
    GByteArray *z;
    guint8 ihdr[13];
    FILE *f;
    gboolean ok;
    int y;
    if (!SizeOk(w, h))
    {
        return FALSE;
    }
    raw = g_malloc(rawLen);
    tmp = g_strconcat(path, ".tmp", NULL);
    for (y = 0; y < h; ++y)
    {
        raw[y * (stride + 1)] = 0;
        memcpy(raw + y * (stride + 1) + 1, rgba + y * stride, stride);
    }
    z = Deflate(raw, rawLen);
    if (!z)
    {
        return FALSE;
    }
    PutBE32(ihdr, (guint32)w);
    PutBE32(ihdr + 4, (guint32)h);
    ihdr[8] = 8;  /* bit depth */
    ihdr[9] = 6;  /* RGBA */
    ihdr[10] = ihdr[11] = ihdr[12] = 0;
    f = fopen(tmp, "wb");
    ok = f && 1 == fwrite(sig, 8, 1, f) && Chunk(f, "IHDR", ihdr, 13) && Chunk(f, "IDAT", z->data, z->len) &&
         Chunk(f, "IEND", NULL, 0);
    if (f && 0 != fclose(f))
    {
        ok = FALSE;
    }
    g_byte_array_unref(z);
    if (!ok || 0 != g_rename(tmp, path))
    {
        (void)g_unlink(tmp);
        return FALSE;
    }
    return TRUE;
}

/* ---- scaling: bilinear on premultiplied alpha (no dark edges) ---- */

static void Axis(int d, int dn, int sn, int *i0, int *i1, guint32 *wt)
{
    gint64 f = ((gint64)(2 * d + 1) * sn * 65536) / (2 * dn) - 32768;
    if (f < 0) f = 0;
    *i0 = (int)(f >> 16);
    if (*i0 >= sn) *i0 = sn - 1;
    *i1 = *i0 + 1 < sn ? *i0 + 1 : *i0;
    *wt = (guint32)(f & 0xffff);
}

/* NULL: a size beyond any window (the byte count would wrap on 32 bit) */
static guint8 *Scale(const guint8 *src, int sw, int sh, int dw, int dh)
{
    guint8 *dst;
    int x, y;
    if (!SizeOk(sw, sh) || !SizeOk(dw, dh))
    {
        return NULL;
    }
    dst = g_malloc((gsize)dw * dh * 4);
    if (sw == dw && sh == dh)
    {
        memcpy(dst, src, (gsize)dw * dh * 4);
        return dst;
    }
    for (y = 0; y < dh; ++y)
    {
        int y0, y1;
        guint32 wy;
        Axis(y, dh, sh, &y0, &y1, &wy);
        for (x = 0; x < dw; ++x)
        {
            int x0, x1, k, c;
            guint32 wx;
            const guint8 *p[4];
            guint64 wgt[4], acc[4] = { 0, 0, 0, 0 };
            guint8 *o = dst + ((gsize)y * dw + x) * 4;
            Axis(x, dw, sw, &x0, &x1, &wx);
            p[0] = src + ((gsize)y0 * sw + x0) * 4;
            p[1] = src + ((gsize)y0 * sw + x1) * 4;
            p[2] = src + ((gsize)y1 * sw + x0) * 4;
            p[3] = src + ((gsize)y1 * sw + x1) * 4;
            wgt[0] = (guint64)(65536 - wx) * (65536 - wy);
            wgt[1] = (guint64)wx * (65536 - wy);
            wgt[2] = (guint64)(65536 - wx) * wy;
            wgt[3] = (guint64)wx * wy;
            for (k = 0; k < 4; ++k)
            {
                for (c = 0; c < 3; ++c)
                {
                    acc[c] += wgt[k] * p[k][c] * p[k][3];
                }
                acc[3] += wgt[k] * p[k][3];
            }
            if (acc[3] < 32768)
            {
                memset(o, 0, 4);
                continue;
            }
            for (c = 0; c < 3; ++c)
            {
                guint64 v = (acc[c] + acc[3] / 2) / acc[3];
                o[c] = (guint8)(v > 255 ? 255 : v);
            }
            o[3] = (guint8)((acc[3] + (1ull << 31)) >> 32);
        }
    }
    return dst;
}

/* ---- pages ---- */

/* gsubdec.c gives a page (streaming thread, under g_lock) */
static void OnPage(const GsubPage *page, void *user)
{
    const PageCtx *ctx = user;
    GString *line;
    int i, written = 0;
    if (page->startMs < 0)
    {
        /* no time: all such pages would show at once */
        if (!g_untimed_warned && g_gst_playbin)
        {
            g_untimed_warned = TRUE;
            gst_element_post_message(g_gst_playbin, gst_message_new_application(GST_OBJECT(g_gst_playbin),
                gst_structure_new("gsub", "line", G_TYPE_STRING,
                                  "{\"GST_WARNING\":{\"msg\":\"picture subtitles without time stamps dropped\"}}", NULL)));
        }
        return;
    }
    line = g_string_new(NULL);
    g_string_append_printf(line, "{\"s_a\":{\"id\":%d,\"s\":%" G_GINT64_FORMAT, ctx->trackId, page->startMs);
    if (page->endMs >= 0)
    {
        g_string_append_printf(line, ",\"e\":%" G_GINT64_FORMAT ",\"r\":[", page->endMs);
    }
    else
    {
        g_string_append(line, ",\"e\":null,\"r\":[");
    }
    for (i = 0; i < page->n; ++i)
    {
        const GsubRect *r = &page->r[i];
        int x, y, w, h;
        g_autofree gchar *name = NULL;
        g_autofree gchar *path = NULL;
        g_autofree guint8 *scaled = NULL;
        if (!GsubRectToWindow(page, i, g_win_w, g_win_h, &x, &y, &w, &h))
        {
            continue;
        }
        /* exteplayer3: <track>_<start>_<rect>; the last part counts on here,
         * a page of the same start after a seek gets a name of its own (the
         * front end may still show the file of the first one) */
        name = g_strdup_printf("%d_%" G_GINT64_FORMAT "_%u.png", ctx->trackId < 0 ? 0 : ctx->trackId,
                               page->startMs < 0 ? 0 : page->startMs, g_file_seq++);
        path = g_build_filename(g_dir, name, NULL);
        scaled = Scale(r->rgba, r->w, r->h, w, h);
        if (!scaled || !WritePng(path, scaled, w, h))
        {
            continue;
        }
        g_string_append_printf(line, "%s{\"x\":%d,\"y\":%d,\"w\":%d,\"h\":%d,\"f\":\"%s\"}", written ? "," : "", x, y, w, h,
                               name);
        ++written;
    }
    g_string_append(line, "]}}");
    g_page_since_flush = TRUE;
    if (g_gst_playbin)
    {
        /* printed by the main loop, in the order of the stream */
        gst_element_post_message(g_gst_playbin, gst_message_new_application(GST_OBJECT(g_gst_playbin),
            gst_structure_new("gsub", "line", G_TYPE_STRING, line->str, NULL)));
    }
    g_string_free(line, TRUE);
}

void GsubBusMessage(const GstStructure *s)
{
    const gchar *line = gst_structure_get_string(s, "line");
    if (line)
    {
        fprintf(stderr, "%s\n", line);
    }
}

void GsubBuffer(GstPad *pad, const GstStructure *caps, GstBuffer *buffer, int trackId)
{
    GsubCodec codec = GsubCodecOf(caps);
    g_autofree gchar *sid = pad ? gst_pad_get_stream_id(pad) : NULL;
    g_autoptr(GstEvent) segEvent = pad ? gst_pad_get_sticky_event(pad, GST_EVENT_SEGMENT, 0) : NULL;
    gint64 ptsMs = -1;
    GstMapInfo map;
    PageCtx ctx;

    if (!GsubEnabled() || GSUB_CODEC_NONE == codec || !gst_buffer_map(buffer, &map, GST_MAP_READ))
    {
        return;
    }
    if (segEvent && GST_BUFFER_PTS_IS_VALID(buffer))
    {
        const GstSegment *segment = NULL;
        guint64 st;
        gst_event_parse_segment(segEvent, &segment);
        st = gst_segment_to_stream_time(segment, GST_FORMAT_TIME, GST_BUFFER_PTS(buffer));
        if (GST_CLOCK_TIME_IS_VALID(st))
        {
            ptsMs = (gint64)GST_TIME_AS_MSECONDS(st);
        }
    }
    /* no time stamp (-1): the later parts of a DVD / PGS display set keep
     * the time of its first part (gsubdec.c); a page without any is dropped
     * in OnPage - tsdemux gives a short local TS file without PTS after a
     * flush seek (it read the whole file before, see g_ts_demux_eos) */
    g_mutex_lock(&g_lock);
    if (!g_dec || GsubDecCodec(g_dec) != codec || g_strcmp0(sid, g_dec_stream))
    {
        /* another track */
        g_clear_pointer(&g_dec, GsubDecFree);
        g_free(g_dec_stream);
        g_dec_stream = g_strdup(sid);
        g_dec = GsubDecNew(codec);
        g_dec_clut_version = 0;
    }
    if (GSUB_CODEC_DVD == codec)
    {
        int vh = g_atomic_int_get(&g_video_h);
        const guint32 *clut = (g_cluts && sid) ? g_hash_table_lookup(g_cluts, sid) : NULL;
        /* DVD: 720 wide, 480 lines for NTSC, else 576 */
        GsubDecSetCanvas(g_dec, 720, 480 == vh ? 480 : 576);
        if (clut && g_dec_clut_version != g_clut_version)
        {
            GsubDecSetClut(g_dec, clut);
            g_dec_clut_version = g_clut_version;
        }
    }
    ctx.trackId = trackId;
    GsubDecFeed(g_dec, map.data, map.size, ptsMs, OnPage, &ctx);
    g_mutex_unlock(&g_lock);
    gst_buffer_unmap(buffer, &map);
}

/* ---- flush: the events of the text sink ---- */

static GstPadProbeReturn SinkEventProbe(G_GNUC_UNUSED GstPad *pad, GstPadProbeInfo *info, G_GNUC_UNUSED gpointer data)
{
    GstEvent *ev = GST_PAD_PROBE_INFO_EVENT(info);
    if (ev && GST_EVENT_FLUSH_STOP == GST_EVENT_TYPE(ev))
    {
        /* one seek reaches the text sink as up to four flushes of the same
         * seqnum (one per input-selector pad): one s_f, unless a page came
         * in between */
        guint32 seqnum = gst_event_get_seqnum(ev);
        gboolean again;
        g_mutex_lock(&g_lock);
        GsubDecReset(g_dec);
        again = g_flush_posted && seqnum == g_flush_seqnum && !g_page_since_flush;
        g_flush_posted = TRUE;
        g_flush_seqnum = seqnum;
        g_page_since_flush = FALSE;
        g_mutex_unlock(&g_lock);
        if (g_gst_playbin && !again)
        {
            gst_element_post_message(g_gst_playbin, gst_message_new_application(GST_OBJECT(g_gst_playbin),
                gst_structure_new("gsub", "line", G_TYPE_STRING, "{\"s_f\":{\"r\":0}}", NULL)));
        }
    }
    return GST_PAD_PROBE_OK;
}

void GsubAttachSink(GstElement *sink)
{
    g_autoptr(GstPad) pad = (GsubEnabled() && sink) ? gst_element_get_static_pad(sink, "sink") : NULL;
    if (pad)
    {
        gst_pad_add_probe(pad, GST_PAD_PROBE_TYPE_EVENT_FLUSH, SinkEventProbe, NULL, NULL);
    }
}

/* ---- DVD colours: matroskademux sends the idx palette as an event ---- */

static GstPadProbeReturn ClutProbe(GstPad *pad, GstPadProbeInfo *info, G_GNUC_UNUSED gpointer data)
{
    GstEvent *ev = GST_PAD_PROBE_INFO_EVENT(info);
    const GstStructure *s = ev ? gst_event_get_structure(ev) : NULL;
    const gchar *what = s ? gst_structure_get_string(s, "event") : NULL;
    guint32 *clut;
    gchar *sid;
    int i;
    if (!s || !gst_structure_has_name(s, "application/x-gst-dvd") || g_strcmp0(what, "dvd-spu-clut-change"))
    {
        return GST_PAD_PROBE_OK;
    }
    sid = gst_pad_get_stream_id(pad);
    if (!sid)
    {
        return GST_PAD_PROBE_OK;
    }
    clut = g_new0(guint32, 16);
    for (i = 0; i < 16; ++i)
    {
        gchar key[8];
        gint v = 0;
        g_snprintf(key, sizeof(key), "clut%02d", i);
        if (gst_structure_get_int(s, key, &v))
        {
            clut[i] = (guint32)v;
        }
    }
    g_mutex_lock(&g_lock);
    if (!g_cluts)
    {
        g_cluts = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_free);
    }
    g_hash_table_replace(g_cluts, sid, clut);
    ++g_clut_version;
    g_mutex_unlock(&g_lock);
    return GST_PAD_PROBE_OK;
}

void GsubWatchDemuxPad(GstPad *pad)
{
    if (GsubEnabled() && pad && g_str_has_prefix(GST_PAD_NAME(pad), "subtitle"))
    {
        gst_pad_add_probe(pad, GST_PAD_PROBE_TYPE_EVENT_DOWNSTREAM, ClutProbe, NULL, NULL);
    }
}
