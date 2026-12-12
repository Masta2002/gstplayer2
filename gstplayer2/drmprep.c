/*
 * Keys a protected stream carries itself (the exteplayer3 extensions):
 *  - MPD: cenc_decryption_key="<key>" / cenc_decryption_keys="<kid>=<key>:..."
 *    attributes (any element)
 *  - HLS fMP4 (CMAF) behind #EXT-X-KEY:METHOD=SAMPLE-AES: URI="key://<key>",
 *    URI="keys://<kid>=<key>:..." or a 16-byte key file.
 * hlsdemux2 cannot play CENC fMP4 behind such a KEY line (it decrypts
 * SAMPLE-AES itself and crashes in libcrypto with these URIs): its playlists
 * then come from a small proxy on 127.0.0.1 that drops those KEY lines. The
 * segments stay at the origin, gst2cencdec decrypts them with the keys.
 * Keys are never written to the log.
 */
#include <poll.h>
#include <stdio.h>
#include <string.h>
#include <gio/gio.h>
#include "backend-internal.h"

#define FETCH_MAX       (8 * 1024 * 1024)
#define FETCH_WAIT_S    20
#define HARVEST_MAX     16
#define PX_DOC          "doc:"
#define PAIR_HEAD       (64 * 1024)
#define PX_CLIENTS_MAX  16
#define PX_LINE_MAX     4096
#define PX_HEADERS_MAX  100
#define PX_TIMEOUT_S    10

static GMutex g_key_lock;
static GHashTable *g_key_seen;        /* key arguments already given to CencAddKey */
static guint g_key_new;               /* keys added by this file */

static gboolean g_mpd_webm;           /* the last MPD has WebM video */
static guint g_max_w, g_max_h;        /* -M: the largest video, 0 none */

static GMutex g_px_lock;
static GPtrArray *g_px_origin;        /* playlist URLs, index = proxy path */
static guint16 g_px_port;
static gint g_px_clients;             /* atomic: client threads running */
static gint g_px_stop;                /* atomic: DrmProxyStop (the exit) */
static GCancellable *g_px_cancel;     /* the accept of the listener */

static GThread *g_prep_thread;        /* DrmPrepare runs (before the command loop) */
static gboolean g_prep_cancel;

/* a command (q) or EOF on stdin while DrmPrepare still fetches: nobody reads
 * stdin before backend_play() returns, a hanging playlist would hold the quit
 * back for FETCH_WAIT_S. Nothing has read stdin yet, poll() on the fd is
 * enough; the proxy thread (playback) is never cancelled. Only before the
 * first open: a restart (recoverTick) runs with polls (j, l) still unread */
static gboolean PrepCancelled(void)
{
    if (g_prep_thread != g_thread_self() || backend_is_opened())
    {
        return FALSE;
    }
    if (!g_prep_cancel)
    {
        struct pollfd p = { .fd = 0, .events = POLLIN, .revents = 0 };
        g_prep_cancel = poll(&p, 1, 0) > 0 && 0 != p.revents;
    }
    return g_prep_cancel;
}

/* ---- fetch with GStreamer's own source (souphttpsrc), -H applied ---- */

typedef struct
{
    GByteArray *out;
    gsize limit;      /* bytes wanted, the rest of the resource is not read */
    gint full;        /* atomic: limit reached */
} FetchBuf_t;

static GstPadProbeReturn FetchProbe(G_GNUC_UNUSED GstPad *pad, GstPadProbeInfo *info, gpointer data)
{
    FetchBuf_t *fb = data;
    GstBuffer *buf = GST_PAD_PROBE_INFO_BUFFER(info);
    GstMapInfo map;
    if (buf && fb->out->len < fb->limit && gst_buffer_map(buf, &map, GST_MAP_READ))
    {
        g_byte_array_append(fb->out, map.data, (guint)MIN(map.size, (gsize)(fb->limit - fb->out->len)));
        gst_buffer_unmap(buf, &map);
    }
    if (fb->limit < FETCH_MAX && fb->out->len >= fb->limit)
    {
        g_atomic_int_set(&fb->full, 1);
    }
    return GST_PAD_PROBE_OK;
}

static gchar *FetchR(const gchar *uri, gsize *len, gsize limit, gchar **final);

/* http:// or https://: what a fetched document may point to (fd://0 would
 * read the player's stdin, file:// / udp:// other things) */
static gboolean HttpUri(const gchar *uri)
{
    return uri && (!g_ascii_strncasecmp(uri, "http://", 7) || !g_ascii_strncasecmp(uri, "https://", 8));
}

/* PrepCancelled, or the exit stops the proxy's fetches */
static gboolean FetchStopped(void)
{
    return PrepCancelled() || g_atomic_int_get(&g_px_stop);
}

/* the whole resource, NUL-terminated; NULL on an error */
static gchar *Fetch(const gchar *uri, gsize *len)
{
    return FetchR(uri, len, FETCH_MAX, NULL);
}

/* the first LIMIT bytes (less: the whole resource), NUL-terminated */
static gchar *FetchN(const gchar *uri, gsize *len, gsize limit)
{
    return FetchR(uri, len, limit, NULL);
}

/* the target of the source's last redirect, NULL without one */
static gchar *FetchRedirect(GstElement *src)
{
    gchar *target = NULL;
    GstQuery *q = gst_query_new_uri();
    if (gst_element_query(src, q))
    {
        gst_query_parse_uri_redirection(q, &target);
    }
    gst_query_unref(q);
    return target;
}

/* FetchN; FINAL (when given) gets the URI the data came from after
 * redirects, NULL without one */
static gchar *FetchR(const gchar *uri, gsize *len, gsize limit, gchar **final)
{
    GstElement *pipe;
    GstElement *src;
    GstElement *sink;
    GstPad *pad;
    GstBus *bus;
    GstMessage *msg;
    GByteArray *out;
    FetchBuf_t fb;
    gboolean ok;

    if (FetchStopped() || !HttpUri(uri))
    {
        return NULL;
    }
    src = gst_element_make_from_uri(GST_URI_SRC, uri, NULL, NULL);
    sink = gst_element_factory_make("fakesink", NULL);
    if (!src || !sink)
    {
        if (src)
        {
            gst_object_unref(gst_object_ref_sink(src));
        }
        if (sink)
        {
            gst_object_unref(gst_object_ref_sink(sink));
        }
        return NULL;
    }
    gstApplyHttpHeaders(src);
    if (g_object_class_find_property(G_OBJECT_GET_CLASS(src), "timeout"))
    {
        g_object_set(src, "timeout", (guint)15, NULL);
    }
    g_object_set(sink, "sync", FALSE, NULL);
    pipe = gst_pipeline_new(NULL);
    gst_bin_add_many(GST_BIN(pipe), src, sink, NULL);
    out = g_byte_array_new();
    if (!gst_element_link(src, sink))
    {
        gst_object_unref(pipe);
        g_byte_array_unref(out);
        return NULL;
    }
    fb.out = out;
    fb.limit = MIN(limit, (gsize)FETCH_MAX);
    fb.full = 0;
    pad = gst_element_get_static_pad(src, "src");
    if (pad)
    {
        gst_pad_add_probe(pad, GST_PAD_PROBE_TYPE_BUFFER, FetchProbe, &fb, NULL);
        gst_object_unref(pad);
    }
    bus = gst_element_get_bus(pipe);
    gst_element_set_state(pipe, GST_STATE_PLAYING);
    msg = NULL;
    for (guint step = 0; step < FETCH_WAIT_S * 100 && !msg && !g_atomic_int_get(&fb.full) && !FetchStopped(); ++step)
    {
        msg = gst_bus_timed_pop_filtered(bus, GST_SECOND / 100, GST_MESSAGE_EOS | GST_MESSAGE_ERROR);
    }
    ok = g_atomic_int_get(&fb.full) || (msg && GST_MESSAGE_EOS == GST_MESSAGE_TYPE(msg));
    if (msg)
    {
        gst_message_unref(msg);
    }
    if (final)
    {
        *final = ok ? FetchRedirect(src) : NULL;
    }
    gst_element_set_state(pipe, GST_STATE_NULL);
    gst_object_unref(bus);
    gst_object_unref(pipe);
    if (!ok)
    {
        g_byte_array_unref(out);
        return NULL;
    }
    if (len)
    {
        *len = out->len;
    }
    g_byte_array_append(out, (const guint8 *)"", 1);
    return (gchar *)g_byte_array_free(out, FALSE);
}

/* ---- keys ---- */

static void KeyAdd(const gchar *arg)
{
    g_mutex_lock(&g_key_lock);
    if (!g_key_seen)
    {
        g_key_seen = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
    }
    if (!g_hash_table_contains(g_key_seen, arg) && CencAddKey(arg))
    {
        g_hash_table_add(g_key_seen, g_strdup(arg));
        ++g_key_new;
    }
    g_mutex_unlock(&g_key_lock);
}

/* "<key>" or "<kid>=<key>[:<kid>=<key>...]" */
static void KeyList(const gchar *list)
{
    g_auto(GStrv) parts = g_strsplit(list, ":", -1);
    for (gchar **p = parts; *p; ++p)
    {
        gchar *eq = NULL;
        g_strstrip(*p);
        if (!**p)
        {
            continue;
        }
        /* the "=" between KID and key, not the base64 padding: the last
         * "=" of a run with more after it */
        for (gchar *c = strchr(*p, '='); c && !eq; c = strchr(c + 1, '='))
        {
            if (c[1] && '=' != c[1])
            {
                eq = c;
            }
        }
        if (eq)
        {
            *eq = ':';
        }
        KeyAdd(*p);
    }
}

static guint KeysNew(void)
{
    guint n;
    g_mutex_lock(&g_key_lock);
    n = g_key_new;
    g_mutex_unlock(&g_key_lock);
    return n;
}

/* the value of NAME="..." in a tag line, NULL without one */
static gchar *TagAttr(const gchar *line, const gchar *name)
{
    g_autofree gchar *pat = g_strdup_printf("%s=", name);
    const gchar *p = line;
    while ((p = strstr(p, pat)))
    {
        /* a whole attribute name: after ':' or ',' */
        if (p > line && (',' == p[-1] || ':' == p[-1]))
        {
            const gchar *v = p + strlen(pat);
            if ('"' == *v)
            {
                const gchar *e = strchr(v + 1, '"');
                return e ? g_strndup(v + 1, (gsize)(e - v - 1)) : NULL;
            }
            return g_strndup(v, strcspn(v, ","));
        }
        p += strlen(pat);
    }
    return NULL;
}

static void KeyFromHlsUri(const gchar *uri, const gchar *base)
{
    if (g_str_has_prefix(uri, "key://"))
    {
        KeyList(uri + 6);
    }
    else if (g_str_has_prefix(uri, "keys://"))
    {
        KeyList(uri + 7);
    }
    else
    {
        g_autofree gchar *abs = gst_uri_join_strings(base, uri);
        gsize len = 0;
        g_autofree gchar *raw = abs ? Fetch(abs, &len) : NULL;
        if (raw && 16 == len)
        {
            gchar hex[33];
            for (int i = 0; i < 16; ++i)
            {
                g_snprintf(hex + 2 * i, 3, "%02x", (guint8)raw[i]);
            }
            KeyAdd(hex);
        }
        else
        {
            LogDiag("drm: HLS key file not usable (%" G_GSIZE_FORMAT " bytes)", raw ? len : 0);
        }
    }
}

/* a KEY line for CENC fMP4 whose key we can take: dropped from the playlist */
static gboolean HlsCencKey(const gchar *line)
{
    g_autofree gchar *method = TagAttr(line, "METHOD");
    g_autofree gchar *format = TagAttr(line, "KEYFORMAT");
    if (!method || (strcmp(method, "SAMPLE-AES") && strcmp(method, "SAMPLE-AES-CTR") && strcmp(method, "ISO-23001-7")))
    {
        return FALSE;
    }
    return !format || !strcmp(format, "identity");
}

static gboolean HlsIsCenc(const gchar *text)
{
    gboolean key = FALSE;
    g_auto(GStrv) lines = g_strsplit(text, "\n", -1);
    if (!strstr(text, "#EXT-X-MAP"))
    {
        /* SAMPLE-AES in MPEG-TS is Apple's own scheme, not CENC */
        return FALSE;
    }
    for (gchar **l = lines; *l && !key; ++l)
    {
        key = g_str_has_prefix(*l, "#EXT-X-KEY:") && HlsCencKey(*l);
    }
    return key;
}

/* the playlist needs the proxy: CENC fMP4, or an AES-128 key given as
 * "key://<hex>" (hlsdemux cannot fetch that) */
static gboolean HlsNeedsProxy(const gchar *text)
{
    return HlsIsCenc(text) || strstr(text, "URI=\"key://") != NULL;
}

/* ---- the playlist proxy ---- */

static gboolean HttpPathEndsWith(const gchar *uri, const gchar *suffix);

static gboolean MpdUri(const gchar *uri)
{
    return HttpPathEndsWith(uri, ".mpd");
}

/* NULL for an origin that is not http(s) (or a "doc:" made here) */
static gchar *ProxyUrl(const gchar *origin)
{
    guint i;
    if (!HttpUri(origin) && !g_str_has_prefix(origin, PX_DOC))
    {
        return NULL;
    }
    g_mutex_lock(&g_px_lock);
    for (i = 0; i < g_px_origin->len; ++i)
    {
        if (!strcmp(g_ptr_array_index(g_px_origin, i), origin))
        {
            break;
        }
    }
    if (i == g_px_origin->len)
    {
        g_ptr_array_add(g_px_origin, g_strdup(origin));
    }
    g_mutex_unlock(&g_px_lock);
    /* the suffix tells the player which pipeline it is; "doc:" = an MPD made
     * here (DrmPairMpd), served as it is */
    return g_strdup_printf("http://127.0.0.1:%u/p/%u.%s", g_px_port, i,
                           (MpdUri(origin) || g_str_has_prefix(origin, PX_DOC)) ? "mpd" : "m3u8");
}

/* the number in ATTR="..." of the tag that starts at TAG, 0 without one */
static guint64 TagNumber(const gchar *tag, const gchar *tagEnd, const gchar *attr)
{
    g_autofree gchar *needle = g_strdup_printf(" %s=\"", attr);
    g_autofree gchar *head = g_strndup(tag, (gsize)(tagEnd - tag));
    const gchar *v = strstr(head, needle);
    return v ? g_ascii_strtoull(v + strlen(needle), NULL, 10) : 0;
}

/* the end of the element that starts at P (<Name ... /> or <Name>...</Name>),
 * before LIMIT (NULL: the end of the text) */
static const gchar *ElementEnd(const gchar *p, const gchar *name, const gchar *limit)
{
    const gchar *gt = strchr(p, '>');
    g_autofree gchar *close = g_strdup_printf("</%s>", name);
    const gchar *c;
    if (!gt || (limit && gt >= limit))
    {
        return NULL;
    }
    if (gt > p && '/' == gt[-1])
    {
        return gt + 1;
    }
    c = limit ? g_strstr_len(gt, limit - gt, close) : strstr(gt, close);
    return c ? c + strlen(close) : NULL;
}

/* the next <Representation element (not <RepresentationIndex) */
static const gchar *NextRep(const gchar *p)
{
    while ((p = strstr(p, "<Representation")))
    {
        gchar c = p[strlen("<Representation")];
        if (g_ascii_isspace(c) || '>' == c || '/' == c)
        {
            return p;
        }
        ++p;
    }
    return NULL;
}

/* the end of the Representation at R: before the next one (an unclosed one
 * made every search run to the end of the set) */
static const gchar *RepEnd(const gchar *r)
{
    return ElementEnd(r, "Representation", NextRep(r + 1));
}

/*
 * WebM video in a DASH MPD: dashdemux starts with the lowest Representation
 * and switches up after the first segment; the new init segment (Tracks)
 * stops the running matroskademux ("Unexpected new TrackNumber"). Each WebM
 * video AdaptationSet keeps one Representation: the best one the -M size
 * allows. The MPD comes from the proxy: a BaseURL of the original place.
 * NULL when there is nothing to change.
 */
static gchar *MpdWebmRewrite(const gchar *text, const gchar *origin)
{
    GString *out = g_string_new(NULL);
    const gchar *p = text, *set;
    gboolean changed = FALSE;
    while ((set = strstr(p, "<AdaptationSet")))
    {
        const gchar *setEnd = ElementEnd(set, "AdaptationSet", NULL);
        g_autofree gchar *block = setEnd ? g_strndup(set, (gsize)(setEnd - set)) : NULL;
        const gchar *r, *best = NULL, *fit = NULL, *low = NULL;
        guint64 fitBw = 0, lowBw = 0;
        guint n = 0;
        if (!block)
        {
            break;
        }
        g_string_append_len(out, p, set - p);
        if (!strstr(block, "video/webm"))
        {
            g_string_append(out, block);
            p = setEnd;
            continue;
        }
        /* the best fitting one, else the lowest (as dashdemux) */
        for (r = NextRep(block); r; r = NextRep(r + 1))
        {
            const gchar *rEnd = RepEnd(r);
            const gchar *tagEnd = strchr(r, '>');
            guint64 bw, w, h;
            gboolean fits;
            if (!rEnd || !tagEnd)
            {
                break;
            }
            bw = TagNumber(r, tagEnd, "bandwidth");
            w = TagNumber(r, tagEnd, "width");
            h = TagNumber(r, tagEnd, "height");
            fits = !g_max_w || !g_max_h || (w <= g_max_w && h <= g_max_h);
            ++n;
            if (fits && (!fit || bw > fitBw))
            {
                fit = r;
                fitBw = bw;
            }
            if (!low || bw < lowBw)
            {
                low = r;
                lowBw = bw;
            }
        }
        best = fit ? fit : low;
        if (n < 2 || !best)
        {
            g_string_append(out, block);
            p = setEnd;
            continue;
        }
        /* the block without the other Representations */
        for (r = block; *r;)
        {
            const gchar *next = NextRep(r);
            const gchar *nEnd = next ? RepEnd(next) : NULL;
            if (!nEnd)
            {
                g_string_append(out, r);
                break;
            }
            g_string_append_len(out, r, next - r);
            if (next - block == best - block)
            {
                g_string_append_len(out, next, nEnd - next);
            }
            r = nEnd;
        }
        changed = TRUE;
        p = setEnd;
    }
    g_string_append(out, p);
    if (!changed)
    {
        g_string_free(out, TRUE);
        return NULL;
    }
    {
        /* segment URLs are relative to the MPD: an absolute BaseURL */
        gchar *s = out->str;
        const gchar *mpd = strstr(s, "<MPD");
        const gchar *mpdGt = mpd ? strchr(mpd, '>') : NULL;
        const gchar *period = strstr(s, "<Period");
        const gchar *bu = strstr(s, "<BaseURL>");
        g_autofree gchar *dir = NULL;
        GString *fin;
        if (!mpdGt)
        {
            g_string_free(out, TRUE);
            return NULL;
        }
        fin = g_string_new(NULL);
        if (bu && (!period || bu < period))
        {
            /* an MPD BaseURL: made absolute */
            const gchar *v = bu + strlen("<BaseURL>");
            const gchar *ve = strstr(v, "</BaseURL>");
            g_autofree gchar *rel = ve ? g_strndup(v, (gsize)(ve - v)) : NULL;
            g_autofree gchar *abs = rel ? gst_uri_join_strings(origin, g_strstrip(rel)) : NULL;
            if (!abs)
            {
                g_string_free(fin, TRUE);
                g_string_free(out, TRUE);
                return NULL;
            }
            g_string_append_len(fin, s, v - s);
            g_string_append(fin, abs);
            g_string_append(fin, ve);
        }
        else
        {
            /* up to the last "/" of the path (gst_uri_join_strings with
             * "." dropped one directory more: init-0.webm 404) */
            gsize pathLen = strcspn(origin, "?#");
            const gchar *slash = g_strrstr_len(origin, (gssize)pathLen, "/");
            dir = slash ? g_strndup(origin, (gsize)(slash + 1 - origin)) : NULL;
            g_string_append_len(fin, s, mpdGt + 1 - s);
            g_string_append_printf(fin, "<BaseURL>%s</BaseURL>", dir ? dir : origin);
            g_string_append(fin, mpdGt + 1);
        }
        g_string_free(out, TRUE);
        return g_string_free(fin, FALSE);
    }
}

/* "key://<32 hex>" of an AES-128 KEY line: the 16 bytes */
static gboolean HexKey(const gchar *hex, gsize len, guint8 out[16])
{
    if (32 != len)
    {
        return FALSE;
    }
    for (int i = 0; i < 16; ++i)
    {
        int hi = g_ascii_xdigit_value(hex[2 * i]);
        int lo = g_ascii_xdigit_value(hex[2 * i + 1]);
        if (hi < 0 || lo < 0)
        {
            return FALSE;
        }
        out[i] = (guint8)(hi << 4 | lo);
    }
    return TRUE;
}

/* URI="..." of a tag made absolute (or a proxy URL for a playlist); FALSE:
 * the line is left out (a URI neither http(s) nor data: - a remote playlist
 * must not make hlsdemux open file:// or fd://) */
static gboolean TagUri(GString *out, const gchar *line, const gchar *base, gboolean playlist)
{
    const gchar *a = strstr(line, "URI=\"");
    const gchar *e = a ? strchr(a + 5, '"') : NULL;
    g_autofree gchar *uri = NULL;
    g_autofree gchar *abs = NULL;
    const gchar *res;
    if (!e)
    {
        g_string_append(out, line);
        return TRUE;
    }
    a += 5;
    uri = g_strndup(a, (gsize)(e - a));
    if (g_str_has_prefix(line, "#EXT-X-KEY:") && g_str_has_prefix(uri, "key://"))
    {
        /* exteplayer3's key in the playlist: hlsdemux fetches it from the proxy */
        guint8 key[16];
        if (HexKey(uri + 6, strlen(uri + 6), key))
        {
            g_string_append_len(out, line, a - line);
            g_string_append_printf(out, "http://127.0.0.1:%u/k/%s", g_px_port, uri + 6);
            g_string_append(out, e);
            return TRUE;
        }
    }
    if (!strstr(uri, "://") || g_str_has_prefix(uri, "http"))
    {
        abs = gst_uri_join_strings(base, uri);
    }
    res = abs ? abs : uri;
    if (!HttpUri(res) && (playlist || g_ascii_strncasecmp(res, "data:", 5)))
    {
        return FALSE;
    }
    g_string_append_len(out, line, a - line);
    if (playlist)
    {
        g_autofree gchar *px = ProxyUrl(res);
        g_string_append(out, px ? px : res);
    }
    else
    {
        g_string_append(out, res);
    }
    g_string_append(out, e);
    return TRUE;
}

/*
 * The playlist as hlsdemux2 gets it: every URI absolute, playlists through
 * the proxy, the CENC KEY lines taken out (their keys go to gst2cencdec).
 */
static gchar *HlsRewrite(const gchar *text, const gchar *base, gboolean takeKeys)
{
    GString *out = g_string_new(NULL);
    g_auto(GStrv) lines = g_strsplit(text, "\n", -1);
    gboolean cenc = HlsIsCenc(text);
    gboolean variant = FALSE;
    gssize item = -1; /* where the EXTINF / EXT-X-STREAM-INF line starts in OUT */
    for (gchar **lp = lines; *lp; ++lp)
    {
        gchar *l = *lp;
        gsize n = strlen(l);
        if (n && '\r' == l[n - 1])
        {
            l[n - 1] = '\0';
        }
        if (!*l)
        {
            if (lp[1])
            {
                g_string_append_c(out, '\n');
            }
            continue;
        }
        if (g_str_has_prefix(l, "#EXT-X-KEY:") && cenc && HlsCencKey(l))
        {
            g_autofree gchar *uri = TagAttr(l, "URI");
            if (uri && takeKeys)
            {
                KeyFromHlsUri(uri, base);
            }
            continue;
        }
        if (g_str_has_prefix(l, "#EXT-X-STREAM-INF") || g_str_has_prefix(l, "#EXTINF"))
        {
            /* the tag of the URI line that follows: left out with it */
            variant = g_str_has_prefix(l, "#EXT-X-STREAM-INF");
            item = (gssize)out->len;
            g_string_append(out, l);
        }
        else if (g_str_has_prefix(l, "#EXT-X-MEDIA:") || g_str_has_prefix(l, "#EXT-X-I-FRAME-STREAM-INF:"))
        {
            if (!TagUri(out, l, base, TRUE))
            {
                continue;
            }
        }
        else if ('#' == l[0])
        {
            if (!TagUri(out, l, base, FALSE))
            {
                continue;
            }
        }
        else
        {
            g_autofree gchar *abs = gst_uri_join_strings(base, l);
            if (!HttpUri(abs))
            {
                /* not http(s) (file://, fd://): the line and its tag out */
                if (item >= 0)
                {
                    g_string_truncate(out, (gsize)item);
                }
                variant = FALSE;
                item = -1;
                continue;
            }
            if (variant)
            {
                g_autofree gchar *px = ProxyUrl(abs);
                g_string_append(out, px ? px : abs);
            }
            else
            {
                g_string_append(out, abs);
            }
            variant = FALSE;
            item = -1;
        }
        g_string_append_c(out, '\n');
    }
    return g_string_free(out, FALSE);
}

static void ProxyReply(GOutputStream *os, const gchar *status, const gchar *type, const void *body, gsize len)
{
    g_autofree gchar *head = g_strdup_printf("HTTP/1.1 %s\r\nContent-Type: %s\r\n"
                                             "Content-Length: %" G_GSIZE_FORMAT "\r\nCache-Control: no-cache\r\n"
                                             "Connection: close\r\n\r\n", status, type, body ? len : 0);
    g_output_stream_write_all(os, head, strlen(head), NULL, NULL, NULL);
    if (body && len)
    {
        g_output_stream_write_all(os, body, len, NULL, NULL, NULL);
    }
}

/* a request line without its "\n"; NULL at the end, on an error (the
 * socket's timeout) or past PX_LINE_MAX */
static gchar *ProxyLine(GDataInputStream *din)
{
    GString *line = g_string_new(NULL);
    for (;;)
    {
        GError *err = NULL;
        guchar c = g_data_input_stream_read_byte(din, NULL, &err);
        if (err)
        {
            g_error_free(err);
            break;
        }
        if ('\n' == c)
        {
            return g_string_free(line, FALSE);
        }
        if (line->len >= PX_LINE_MAX)
        {
            break;
        }
        g_string_append_c(line, (gchar)c);
    }
    g_string_free(line, TRUE);
    return NULL;
}

static gpointer ProxyClient(gpointer data)
{
    GSocketConnection *conn = data;
    GDataInputStream *din = g_data_input_stream_new(g_io_stream_get_input_stream(G_IO_STREAM(conn)));
    GOutputStream *os = g_io_stream_get_output_stream(G_IO_STREAM(conn));
    g_autofree gchar *req = ProxyLine(din);
    g_autofree gchar *origin = NULL;
    guint idx = G_MAXUINT;
    guint lines = 0;
    gchar *h;
    g_filter_input_stream_set_close_base_stream(G_FILTER_INPUT_STREAM(din), FALSE);
    /* the request headers up to the empty line */
    while (req && lines++ < PX_HEADERS_MAX && (h = ProxyLine(din)))
    {
        gboolean end = !*h || !strcmp(h, "\r");
        g_free(h);
        if (end)
        {
            break;
        }
    }
    if (req && g_str_has_prefix(req, "GET /k/"))
    {
        /* the key of an AES-128 "key://<hex>" line (HlsRewrite) */
        guint8 key[16];
        const gchar *hex = req + 7;
        if (HexKey(hex, strspn(hex, "0123456789abcdefABCDEF"), key))
        {
            ProxyReply(os, "200 OK", "application/octet-stream", key, sizeof(key));
        }
        else
        {
            ProxyReply(os, "404 Not Found", "text/plain", NULL, 0);
        }
    }
    else if (req && 1 == sscanf(req, "GET /p/%u.", &idx))
    {
        g_mutex_lock(&g_px_lock);
        if (idx < g_px_origin->len)
        {
            origin = g_strdup(g_ptr_array_index(g_px_origin, idx));
        }
        g_mutex_unlock(&g_px_lock);
    }
    if (req && g_str_has_prefix(req, "GET /k/"))
    {
        /* answered above */
    }
    else if (!origin)
    {
        ProxyReply(os, "404 Not Found", "text/plain", NULL, 0);
    }
    else if (g_str_has_prefix(origin, PX_DOC))
    {
        const gchar *doc = origin + strlen(PX_DOC);
        ProxyReply(os, "200 OK", "application/dash+xml", doc, strlen(doc));
    }
    else
    {
        g_autofree gchar *text = Fetch(origin, NULL);
        gboolean mpd = MpdUri(origin);
        g_autofree gchar *body = !text ? NULL : mpd ? MpdWebmRewrite(text, origin) : HlsRewrite(text, origin, TRUE);
        if (mpd && text && !body)
        {
            body = g_strdup(text); /* nothing to change (any more) */
        }
        ProxyReply(os, body ? "200 OK" : "502 Bad Gateway", mpd ? "application/dash+xml" : "application/vnd.apple.mpegurl",
                   body, body ? strlen(body) : 0);
    }
    g_object_unref(din);
    g_io_stream_close(G_IO_STREAM(conn), NULL, NULL);
    g_object_unref(conn);
    g_atomic_int_add(&g_px_clients, -1);
    return NULL;
}

static gpointer ProxyAccept(gpointer data)
{
    GSocketListener *listener = data;
    while (!g_atomic_int_get(&g_px_stop))
    {
        GSocketConnection *conn = g_socket_listener_accept(listener, NULL, g_px_cancel, NULL);
        GThread *client = NULL;
        if (!conn)
        {
            if (!g_atomic_int_get(&g_px_stop))
            {
                g_usleep(100000);
            }
            continue;
        }
        /* a client that does not read or write holds its thread at most
         * PX_TIMEOUT_S per call; at most PX_CLIENTS_MAX at a time */
        g_socket_set_timeout(g_socket_connection_get_socket(conn), PX_TIMEOUT_S);
        if (g_atomic_int_add(&g_px_clients, 1) < PX_CLIENTS_MAX && !g_atomic_int_get(&g_px_stop))
        {
            client = g_thread_try_new("gst2-hlsproxy", ProxyClient, conn, NULL);
        }
        if (client)
        {
            g_thread_unref(client);
        }
        else
        {
            g_atomic_int_add(&g_px_clients, -1);
            g_io_stream_close(G_IO_STREAM(conn), NULL, NULL);
            g_object_unref(conn);
        }
    }
    g_socket_listener_close(listener);
    g_object_unref(listener);
    return NULL;
}

static gboolean ProxyStart(void)
{
    GSocketListener *listener;
    GThread *accept;
    g_autoptr(GInetAddress) lo = NULL;
    g_autoptr(GSocketAddress) sa = NULL;
    g_autoptr(GSocketAddress) eff = NULL;
    if (g_px_port)
    {
        return TRUE;
    }
    listener = g_socket_listener_new();
    lo = g_inet_address_new_loopback(G_SOCKET_FAMILY_IPV4);
    sa = g_inet_socket_address_new(lo, 0);
    if (!g_socket_listener_add_address(listener, sa, G_SOCKET_TYPE_STREAM, G_SOCKET_PROTOCOL_TCP, NULL, &eff, NULL))
    {
        g_object_unref(listener);
        return FALSE;
    }
    g_px_cancel = g_cancellable_new();
    g_px_origin = g_ptr_array_new_with_free_func(g_free);
    accept = g_thread_try_new("gst2-hlsproxy", ProxyAccept, listener, NULL);
    if (!accept)
    {
        g_clear_pointer(&g_px_origin, g_ptr_array_unref);
        g_clear_object(&g_px_cancel);
        g_object_unref(listener);
        return FALSE;
    }
    g_px_port = g_inet_socket_address_get_port(G_INET_SOCKET_ADDRESS(eff));
    /* lives as long as the process (DrmProxyStop at the exit) */
    g_thread_unref(accept);
    return TRUE;
}

/* at the exit: no new clients, the fetches of the running ones end (their
 * wait loop), up to 0.5 s for them to finish */
void DrmProxyStop(void)
{
    g_atomic_int_set(&g_px_stop, 1);
    if (!g_px_port)
    {
        return;
    }
    g_cancellable_cancel(g_px_cancel);
    for (guint i = 0; i < 50 && g_atomic_int_get(&g_px_clients) > 0; ++i)
    {
        g_usleep(10000);
    }
}

/* ---- entry points ---- */

static gboolean HttpPathEndsWith(const gchar *uri, const gchar *suffix)
{
    g_autofree gchar *path = g_strndup(uri, strcspn(uri, "?#"));
    return (g_str_has_prefix(path, "http://") || g_str_has_prefix(path, "https://")) && g_str_has_suffix(path, suffix);
}

static void KeysFromMpd(const gchar *text)
{
    static const gchar *const names[] = { "cenc_decryption_key=\"", "cenc_decryption_keys=\"" };
    for (guint n = 0; n < G_N_ELEMENTS(names); ++n)
    {
        const gchar *p = text;
        while ((p = strstr(p, names[n])))
        {
            const gchar *v = p + strlen(names[n]);
            const gchar *e = strchr(v, '"');
            g_autofree gchar *list = NULL;
            if (!e)
            {
                break;
            }
            list = g_strndup(v, (gsize)(e - v));
            KeyList(list);
            p = e;
        }
    }
}

/*
 * Before a play: keys in the MPD / HLS playlists. Returns the URI to play
 * instead (the HLS proxy), or NULL to play the given one.
 */
gchar *DrmPrepare(const gchar *uri, gboolean *redirected)
{
    guint before = KeysNew();
    gchar *play = NULL;
    /* where the playlist came from after redirects: the base of its
     * relative URIs, and what playbin plays (below) */
    g_autofree gchar *final = NULL;
    const gchar *ext = NULL;
    if (redirected)
    {
        *redirected = FALSE;
    }
    if (g_px_port)
    {
        g_autofree gchar *own = g_strdup_printf("http://127.0.0.1:%u/", g_px_port);
        if (g_str_has_prefix(uri, own))
        {
            return NULL;
        }
    }
    g_mpd_webm = FALSE;
    g_prep_cancel = FALSE;
    g_prep_thread = g_thread_self();
    if (HttpPathEndsWith(uri, ".mpd"))
    {
        g_autofree gchar *mpd = FetchR(uri, NULL, FETCH_MAX, &final);
        ext = ".mpd";
        if (final)
        {
            uri = final;
        }
        g_mpd_webm = mpd && strstr(mpd, "video/webm");
        if (mpd && strstr(mpd, "cenc_decryption_key"))
        {
            KeysFromMpd(mpd);
        }
        if (g_mpd_webm && !g_prep_cancel)
        {
            /* WebM video with more than one Representation: one through
             * the proxy (MpdWebmRewrite) */
            g_autofree gchar *one = MpdWebmRewrite(mpd, uri);
            if (one && ProxyStart() && (play = ProxyUrl(uri)))
            {
                LogDiag("dash: WebM video, one Representation through the MPD proxy %s", play);
            }
        }
    }
    else if (HttpPathEndsWith(uri, ".m3u8"))
    {
        g_autofree gchar *top = FetchR(uri, NULL, FETCH_MAX, &final);
        ext = ".m3u8";
        if (final)
        {
            uri = final;
        }
        g_autoptr(GPtrArray) media = g_ptr_array_new_with_free_func(g_free);
        gboolean cenc = FALSE;
        if (top && strstr(top, "#EXT-X-STREAM-INF"))
        {
            /* a master playlist: the first variant and the renditions */
            g_auto(GStrv) lines = g_strsplit(top, "\n", -1);
            g_autofree gchar *first_variant = NULL;
            gboolean variant = FALSE;
            gboolean first = TRUE;
            for (gchar **l = lines; *l && media->len < HARVEST_MAX; ++l)
            {
                g_strchomp(*l);
                if (g_str_has_prefix(*l, "#EXT-X-STREAM-INF"))
                {
                    variant = TRUE;
                }
                else if (g_str_has_prefix(*l, "#EXT-X-MEDIA:"))
                {
                    g_autofree gchar *u = TagAttr(*l, "URI");
                    if (u)
                    {
                        g_ptr_array_add(media, gst_uri_join_strings(uri, u));
                    }
                }
                else if (**l && '#' != **l)
                {
                    if (variant && first)
                    {
                        first_variant = gst_uri_join_strings(uri, *l);
                        g_ptr_array_add(media, g_strdup(first_variant));
                        first = FALSE;
                    }
                    variant = FALSE;
                }
            }
            /* the variant decides: a CENC one is the reason for the proxy.
             * The renditions only when the variant uses a sample-encryption
             * method at all - a clear or plain AES-128 video (key over http)
             * means the same for its renditions; they were fetched one after
             * the other on every play (a PlutoTV film: 3 requests, 1.6 s
             * before playbin started; up to 16 with many languages) */
            if (first_variant)
            {
                g_autofree gchar *text = Fetch(first_variant, NULL);
                cenc = text && HlsNeedsProxy(text);
                if (!cenc && !(text && (strstr(text, "METHOD=SAMPLE-AES") || strstr(text, "METHOD=ISO-23001-7"))))
                {
                    LogDiag("drm: the first variant has no sample encryption, its renditions are not checked");
                    g_ptr_array_set_size(media, 0);
                }
            }
            for (guint i = 0; i < media->len && !cenc; ++i)
            {
                const gchar *m = g_ptr_array_index(media, i);
                g_autofree gchar *text = NULL;
                if (!m || (first_variant && !strcmp(m, first_variant)))
                {
                    continue;
                }
                text = Fetch(m, NULL);
                cenc = text && HlsNeedsProxy(text);
            }
        }
        else if (top)
        {
            cenc = HlsNeedsProxy(top);
        }
        if (cenc && !g_prep_cancel && HttpUri(uri) && ProxyStart())
        {
            /* the keys now, before any segment: rewrite every known playlist once */
            g_autofree gchar *r = HlsRewrite(top, uri, TRUE);
            for (guint i = 0; i < media->len; ++i)
            {
                const gchar *m = g_ptr_array_index(media, i);
                g_autofree gchar *text = m ? Fetch(m, NULL) : NULL;
                g_autofree gchar *rm = text ? HlsRewrite(text, m, TRUE) : NULL;
            }
            play = ProxyUrl(uri);
            LogDiag("drm: HLS keys through the playlist proxy %s", play);
        }
    }
    if (!play && final && !g_prep_cancel && HttpPathEndsWith(final, ext))
    {
        /* playbin plays the redirect target: a second request to the
         * first URI is a second session at an IPTV panel (Xtream: a new
         * token, the line's connection limit - 403 for gstplayer2 only,
         * exteplayer3 asks once). A restart goes to the first URI again */
        play = g_strdup(final);
        if (redirected)
        {
            *redirected = TRUE;
        }
        LogDiag("prep: plays the redirect target of the checked playlist");
    }
    g_prep_thread = NULL;
    if (g_prep_cancel)
    {
        LogDiag("drm: playlist check stopped (input on stdin)");
    }
    if (KeysNew() != before)
    {
        LogDiag("drm: %u key(s) from the playlist", KeysNew() - before);
        CencRegister();
    }
    return play;
}

/* ---- a YouTube video + audio pair as an on-demand MPD ---- */

typedef struct
{
    guint64 sidx_start;   /* the index (sidx) box: indexRange */
    guint64 sidx_end;
    double duration;      /* the sum of the index, 0 unknown */
} Mp4Head_t;

static guint32 Be32(const guint8 *p)
{
    return ((guint32)p[0] << 24) | ((guint32)p[1] << 16) | ((guint32)p[2] << 8) | p[3];
}

/* ftyp, moov, then sidx before the first fragment: the init segment is
 * everything before the sidx */
static gboolean Mp4Head(const guint8 *d, gsize n, Mp4Head_t *h)
{
    guint64 off = 0;
    gboolean moov = FALSE;
    memset(h, 0, sizeof(*h));
    if (n < 8 || memcmp(d + 4, "ftyp", 4))
    {
        return FALSE;
    }
    while (off + 8 <= n)
    {
        guint64 size = Be32(d + off);
        guint64 hdr = 8;
        const guint8 *type = d + off + 4;
        if (1 == size)
        {
            if (off + 16 > n)
            {
                return FALSE;
            }
            size = ((guint64)Be32(d + off + 8) << 32) | Be32(d + off + 12);
            hdr = 16;
        }
        if (size < hdr)
        {
            return FALSE;
        }
        if (!memcmp(type, "moov", 4))
        {
            moov = TRUE;
        }
        else if (!memcmp(type, "sidx", 4))
        {
            guint64 p = off + 8;
            h->sidx_start = off;
            h->sidx_end = off + size - 1;
            /* compared as a distance: a 64 bit size must not wrap; the
             * count is at 30 (version 0) or 38 (version 1) */
            if (moov && size <= n - off && size >= 32 && size >= (0 == d[p] ? 32U : 40U))
            {
                guint8 version = d[p];
                guint32 timescale = Be32(d + p + 8);
                guint64 sum = 0;
                guint count;
                p += 12 + (0 == version ? 8 : 16) + 2;
                count = ((guint)d[p] << 8) | d[p + 1];
                p += 2;
                for (guint i = 0; i < count && p + 12 <= off + size; ++i, p += 12)
                {
                    sum += Be32(d + p + 4);
                }
                h->duration = timescale ? (double)sum / timescale : 0.0;
            }
            return moov;
        }
        else if (!memcmp(type, "moof", 4) || !memcmp(type, "mdat", 4))
        {
            /* fragments without an index first, or a plain MP4 */
            return FALSE;
        }
        if (size > n - off)
        {
            break; /* past the head that was read */
        }
        off += size;
    }
    return FALSE;
}

static gboolean PairHead(const gchar *uri, Mp4Head_t *h, gboolean *ebml)
{
    gsize len = 0;
    g_autofree gchar *head = FetchN(uri, &len, PAIR_HEAD);
    if (ebml)
    {
        /* the EBML magic: a WebM / Matroska file */
        *ebml = head && len >= 4 && 0 == memcmp(head, "\x1a\x45\xdf\xa3", 4);
    }
    return head && Mp4Head((const guint8 *)head, len, h);
}

static gchar *PairRep(const gchar *mime, const gchar *id, guint bandwidth, const gchar *uri, const Mp4Head_t *h)
{
    g_autofree gchar *base = g_markup_escape_text(uri, -1);
    return g_strdup_printf("  <AdaptationSet mimeType=\"%s\" segmentAlignment=\"true\">\n"
                           "   <Representation id=\"%s\" bandwidth=\"%u\">\n"
                           "    <BaseURL>%s</BaseURL>\n"
                           "    <SegmentBase indexRange=\"%" G_GUINT64_FORMAT "-%" G_GUINT64_FORMAT "\">"
                           "<Initialization range=\"0-%" G_GUINT64_FORMAT "\"/></SegmentBase>\n"
                           "   </Representation>\n"
                           "  </AdaptationSet>\n",
                           mime, id, bandwidth, base, h->sidx_start, h->sidx_end, h->sidx_start - 1);
}

/*
 * -x with a video and an audio MP4 that both start with an index (YouTube's
 * DASH files, "&suburi=" from the YouTube plugin): one on-demand MPD for both
 * through the proxy. With playbin's suburi the two qtdemux play in push mode
 * and cannot seek fragments - every seek and fast forward failed; dashdemux
 * seeks by the index. NULL: not such a pair, played as before; *webm then
 * says whether the video is WebM (YouTube's VP9).
 */
gchar *DrmPairMpd(const gchar *video, const gchar *audio, gboolean *webm)
{
    Mp4Head_t vh;
    Mp4Head_t ah;
    gboolean ok;
    double duration;
    g_autofree gchar *vrep = NULL;
    g_autofree gchar *arep = NULL;
    g_autofree gchar *doc = NULL;
    gchar *play;

    if (!video || !audio ||
        !(g_str_has_prefix(video, "http://") || g_str_has_prefix(video, "https://")) ||
        !(g_str_has_prefix(audio, "http://") || g_str_has_prefix(audio, "https://")) ||
        HttpPathEndsWith(video, ".mpd") || HttpPathEndsWith(video, ".m3u8") ||
        HttpPathEndsWith(audio, ".m3u8"))
    {
        return NULL;
    }
    g_prep_cancel = FALSE;
    g_prep_thread = g_thread_self();
    ok = PairHead(video, &vh, webm) && PairHead(audio, &ah, NULL);
    g_prep_thread = NULL;
    if (!ok)
    {
        LogDiag("pair: video / audio not both indexed MP4, played as two streams");
        return NULL;
    }
    duration = MAX(vh.duration, ah.duration);
    vrep = PairRep("video/mp4", "v", 4000000, video, &vh);
    arep = PairRep("audio/mp4", "a", 128000, audio, &ah);
    doc = g_strdup_printf(PX_DOC "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
                          "<MPD xmlns=\"urn:mpeg:dash:schema:mpd:2011\" type=\"static\" minBufferTime=\"PT2S\"\n"
                          " profiles=\"urn:mpeg:dash:profile:isoff-on-demand:2011\" mediaPresentationDuration=\"PT%.3fS\">\n"
                          " <Period>\n%s%s </Period>\n</MPD>\n",
                          duration, vrep, arep);
    if (duration <= 0 || !ProxyStart())
    {
        return NULL;
    }
    g_mpd_webm = FALSE;
    play = ProxyUrl(doc);
    LogDiag("pair: video + audio MP4 as an on-demand MPD %s (%.1f s, index %" G_GUINT64_FORMAT
            "+%" G_GUINT64_FORMAT " / %" G_GUINT64_FORMAT "+%" G_GUINT64_FORMAT ")",
            play, duration, vh.sidx_start, vh.sidx_end - vh.sidx_start + 1, ah.sidx_start,
            ah.sidx_end - ah.sidx_start + 1);
    return play;
}

/*
 * WebM video in the last MPD: a switch to another Representation brings a
 * new init segment (Tracks) into the running matroskademux - "Unexpected new
 * TrackNumber", the stream stops. The demuxer then gets a fixed connection
 * speed: it keeps the Representation it starts with (-M still limits it).
 */
void DrmSetMaxVideo(guint width, guint height)
{
    g_max_w = width;
    g_max_h = height;
}

gboolean DrmMpdWebm(void)
{
    return g_mpd_webm;
}
