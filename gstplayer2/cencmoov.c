/*
 * CENC in an MP4 without fragments: qtdemux reads the sample encryption
 * info only from moof / traf and pushes the samples of such a file as if
 * they were clear (ffmpeg -encryption_scheme writes senc / saiz / saio into
 * the stbl of each track). This watches the data qtdemux reads, takes the
 * moov out of it and keeps per track what the decryptor needs: the time,
 * size and IV / subsample map of every sample, the KID and the scheme.
 * gst2cencdec looks a sample up by its track (the stream-id ends in the
 * track id) and its decode time, the size has to match.
 */
#include <stdio.h>
#include <string.h>
#include <gst/gst.h>

#include "backend-internal.h"

#define FOURCC(a, b, c, d) ((guint32)(a) << 24 | (guint32)(b) << 16 | (guint32)(c) << 8 | (guint32)(d))
#define MOOV_MAX (64U * 1024U * 1024U)

typedef struct
{
    guint32 trackId;
    gboolean cbcs;
    guint8 kid[16];
    guint ivSize;               /* per sample IV, 0: the constant IV */
    guint8 constIv[16];
    guint crypt, skip;          /* cbcs pattern */
    guint n;                    /* samples */
    guint64 *dtsNs;
    guint32 *size;
    guint32 *auxOff;            /* the sample's entry in aux */
    guint32 *auxLen;
    guint8 *aux;                /* a copy of the senc entries / aux info */
    gsize auxSize;
    gboolean subsamples;        /* entries carry a subsample map */
} CencTrack_t;

static GMutex g_lock;
static GPtrArray *g_tracks;     /* CencTrack_t*, of the last moov read */

typedef struct
{
    guint64 nextTop;            /* offset of the next top level box */
    guint64 moovAt;
    guint64 moovSize;
    GByteArray *moov;           /* collected from moovAt on */
    guint64 pos;                /* push mode without offsets: bytes seen */
    gboolean done;
} MoovWatch_t;

static guint32 Be32(const guint8 *p)
{
    return (guint32)p[0] << 24 | (guint32)p[1] << 16 | (guint32)p[2] << 8 | p[3];
}

static guint64 Be64(const guint8 *p)
{
    return (guint64)Be32(p) << 32 | Be32(p + 4);
}

static void TrackFree(gpointer p)
{
    CencTrack_t *t = p;
    g_free(t->dtsNs);
    g_free(t->size);
    g_free(t->auxOff);
    g_free(t->auxLen);
    g_free(t->aux);
    g_free(t);
}

/* the child box TYPE in [p, end): its body and length, FALSE without one */
static gboolean Child(const guint8 *p, const guint8 *end, guint32 type, const guint8 **body, gsize *len)
{
    while (end - p >= 8)
    {
        guint64 size = Be32(p);
        gsize hdr = 8;
        if (1 == size)
        {
            if (end - p < 16)
            {
                return FALSE;
            }
            size = Be64(p + 8);
            hdr = 16;
        }
        else if (0 == size)
        {
            size = (guint64)(end - p);
        }
        if (size < hdr || size > (guint64)(end - p))
        {
            return FALSE;
        }
        if (Be32(p + 4) == type)
        {
            *body = p + hdr;
            *len = (gsize)size - hdr;
            return TRUE;
        }
        p += size;
    }
    return FALSE;
}

/* a path of child boxes, e.g. mdia/minf/stbl */
static gboolean Path(const guint8 *p, gsize len, const guint32 *types, guint n, const guint8 **body, gsize *blen)
{
    guint i;
    for (i = 0; i < n; ++i)
    {
        if (!Child(p, p + len, types[i], &p, &len))
        {
            return FALSE;
        }
    }
    *body = p;
    *blen = len;
    return TRUE;
}

/* sinf in a sample entry: its children come after fields whose length
 * depends on the entry type - looked for by name and a fitting size */
static gboolean FindSinf(const guint8 *entry, gsize len, const guint8 **body, gsize *blen)
{
    gsize i;
    for (i = 8; i + 8 <= len; ++i)
    {
        if (!memcmp(entry + i + 4, "sinf", 4))
        {
            guint32 size = Be32(entry + i);
            if (size >= 8 && size <= len - i)
            {
                *body = entry + i + 8;
                *blen = size - 8;
                return TRUE;
            }
        }
    }
    return FALSE;
}

/* scheme and tenc of the first sample entry; FALSE when it is not CENC */
static gboolean Scheme(CencTrack_t *t, const guint8 *stbl, gsize stblLen)
{
    const guint8 *stsd, *sinf, *b;
    gsize stsdLen, sinfLen, l;
    guint32 entryLen;
    if (!Child(stbl, stbl + stblLen, FOURCC('s', 't', 's', 'd'), &stsd, &stsdLen) || stsdLen < 16)
    {
        return FALSE;
    }
    entryLen = Be32(stsd + 8);
    if (entryLen < 8 || entryLen > stsdLen - 8 || !FindSinf(stsd + 8, entryLen, &sinf, &sinfLen))
    {
        return FALSE;
    }
    if (!Child(sinf, sinf + sinfLen, FOURCC('s', 'c', 'h', 'm'), &b, &l) || l < 8)
    {
        return FALSE;
    }
    if (FOURCC('c', 'b', 'c', 's') == Be32(b + 4))
    {
        t->cbcs = TRUE;
    }
    else if (FOURCC('c', 'e', 'n', 'c') != Be32(b + 4))
    {
        return FALSE; /* cens / cbc1: not taken by the decryptor either */
    }
    {
        static const guint32 path[] = { FOURCC('s', 'c', 'h', 'i'), FOURCC('t', 'e', 'n', 'c') };
        if (!Path(sinf, sinfLen, path, 2, &b, &l) || l < 24)
        {
            return FALSE;
        }
    }
    if (b[0] >= 1)
    {
        t->crypt = b[5] >> 4;
        t->skip = b[5] & 15;
    }
    t->ivSize = b[7];
    memcpy(t->kid, b + 8, 16);
    if (b[6] && 0 == t->ivSize && l >= 25 && b[24] <= 16 && l >= 25U + b[24])
    {
        memcpy(t->constIv, b + 25, b[24]);
    }
    return 0 == t->ivSize || 8 == t->ivSize || 16 == t->ivSize;
}

/* the decode time and size of every sample (stts, stsz) */
static gboolean Samples(CencTrack_t *t, const guint8 *stbl, gsize stblLen, guint32 timescale)
{
    const guint8 *b;
    gsize l, i;
    guint32 fixed, entries;
    guint64 dts = 0;
    guint k = 0;
    if (!Child(stbl, stbl + stblLen, FOURCC('s', 't', 's', 'z'), &b, &l) || l < 12)
    {
        return FALSE;
    }
    fixed = Be32(b + 4);
    t->n = Be32(b + 8);
    if (0 == t->n || t->n > 10000000 || (0 == fixed && l < 12 + (gsize)t->n * 4))
    {
        return FALSE;
    }
    t->size = g_new(guint32, t->n);
    t->dtsNs = g_new0(guint64, t->n);
    for (i = 0; i < t->n; ++i)
    {
        t->size[i] = fixed ? fixed : Be32(b + 12 + i * 4);
    }
    if (!Child(stbl, stbl + stblLen, FOURCC('s', 't', 't', 's'), &b, &l) || l < 8)
    {
        return FALSE;
    }
    entries = Be32(b + 4);
    for (i = 0; i < entries && 8 + (i + 1) * 8 <= l && k < t->n; ++i)
    {
        guint32 count = Be32(b + 8 + i * 8), delta = Be32(b + 12 + i * 8), c;
        for (c = 0; c < count && k < t->n; ++c)
        {
            /* as qtdemux: QTSTREAMTIME_TO_GSTTIME */
            t->dtsNs[k++] = gst_util_uint64_scale(dts, GST_SECOND, timescale);
            dts += delta;
        }
    }
    return k == t->n;
}

/* an aux entry: IV, then (with subsamples) a count and 6 bytes each */
static gsize EntryLen(const CencTrack_t *t, const guint8 *p, gsize left)
{
    gsize len = t->ivSize;
    if (t->subsamples)
    {
        if (left < len + 2)
        {
            return 0;
        }
        len += 2 + (gsize)(((guint)p[len] << 8) | p[len + 1]) * 6;
    }
    return len <= left ? len : 0;
}

/* the sample encryption info: senc in the stbl, else saiz / saio pointing
 * into the moov (moovAt: the file offset of the moov box) */
static gboolean Aux(CencTrack_t *t, const guint8 *stbl, gsize stblLen, const guint8 *moov, gsize moovLen,
                    guint64 moovAt)
{
    const guint8 *b, *p = NULL;
    gsize l, left = 0, i;
    const guint8 *sizes = NULL;
    guint8 fixedSize = 0;
    if (Child(stbl, stbl + stblLen, FOURCC('s', 'e', 'n', 'c'), &b, &l) && l >= 8 && Be32(b + 4) == t->n)
    {
        t->subsamples = (b[3] & 2) != 0;
        p = b + 8;
        left = l - 8;
    }
    else
    {
        const guint8 *z, *o;
        gsize zl, ol;
        guint64 off;
        guint32 count;
        gsize skipZ = 0, skipO = 0;
        if (!Child(stbl, stbl + stblLen, FOURCC('s', 'a', 'i', 'z'), &z, &zl) ||
            !Child(stbl, stbl + stblLen, FOURCC('s', 'a', 'i', 'o'), &o, &ol) || zl < 9 || ol < 12)
        {
            return FALSE;
        }
        if (z[3] & 1)
        {
            skipZ = 8; /* aux_info_type + parameter */
        }
        if (o[3] & 1)
        {
            skipO = 8;
        }
        if (zl < 9 + skipZ || ol < 12 + skipO)
        {
            return FALSE;
        }
        fixedSize = z[4 + skipZ];
        count = Be32(z + 5 + skipZ);
        if (count != t->n || Be32(o + 4 + skipO) < 1)
        {
            return FALSE;
        }
        if (0 == fixedSize)
        {
            if (zl < 9 + skipZ + count)
            {
                return FALSE;
            }
            sizes = z + 9 + skipZ;
        }
        off = o[0] ? Be64(o + 8 + skipO) : Be32(o + 8 + skipO);
        if (off < moovAt || off - moovAt >= moovLen)
        {
            return FALSE; /* in the mdat: not read here */
        }
        p = moov + (off - moovAt);
        left = moovLen - (gsize)(off - moovAt);
        t->subsamples = (sizes ? sizes[0] : fixedSize) > t->ivSize;
    }
    t->auxOff = g_new(guint32, t->n);
    t->auxLen = g_new(guint32, t->n);
    {
        gsize at = 0;
        for (i = 0; i < t->n; ++i)
        {
            gsize len;
            if (sizes || fixedSize)
            {
                len = sizes ? sizes[i] : fixedSize;
                if (len > left - at)
                {
                    return FALSE;
                }
            }
            else if (0 == (len = EntryLen(t, p + at, left - at)) && (t->ivSize || t->subsamples))
            {
                return FALSE;
            }
            t->auxOff[i] = (guint32)at;
            t->auxLen[i] = (guint32)len;
            at += len;
        }
        t->auxSize = at;
        t->aux = g_malloc(at ? at : 1);
        memcpy(t->aux, p, at);
    }
    return TRUE;
}

static CencTrack_t *Track(const guint8 *trak, gsize len, const guint8 *moov, gsize moovLen, guint64 moovAt)
{
    static const guint32 stblPath[] = { FOURCC('m', 'd', 'i', 'a'), FOURCC('m', 'i', 'n', 'f'), FOURCC('s', 't', 'b', 'l') };
    static const guint32 mdhdPath[] = { FOURCC('m', 'd', 'i', 'a'), FOURCC('m', 'd', 'h', 'd') };
    const guint8 *b, *stbl;
    gsize l, stblLen;
    guint32 timescale;
    CencTrack_t *t = g_new0(CencTrack_t, 1);
    if (!Child(trak, trak + len, FOURCC('t', 'k', 'h', 'd'), &b, &l) || l < 24)
    {
        goto fail;
    }
    t->trackId = b[0] ? Be32(b + 20) : Be32(b + 12);
    if (!Path(trak, len, mdhdPath, 2, &b, &l) || l < 24)
    {
        goto fail;
    }
    timescale = b[0] ? Be32(b + 20) : Be32(b + 12);
    if (0 == timescale || !Path(trak, len, stblPath, 3, &stbl, &stblLen) || !Scheme(t, stbl, stblLen) ||
        !Samples(t, stbl, stblLen, timescale) || !Aux(t, stbl, stblLen, moov, moovLen, moovAt))
    {
        goto fail;
    }
    return t;
fail:
    TrackFree(t);
    return NULL;
}

/* the moov body: its tracks with CENC info */
static void MoovParse(const guint8 *moov, gsize len, guint64 moovAt)
{
    GPtrArray *tracks = g_ptr_array_new_with_free_func(TrackFree);
    const guint8 *p = moov + (1 == Be32(moov) ? 16 : 8), *end = moov + len;
    while (end - p >= 8)
    {
        const guint8 *body;
        gsize blen;
        if (!Child(p, end, FOURCC('t', 'r', 'a', 'k'), &body, &blen))
        {
            break;
        }
        {
            CencTrack_t *t = Track(body, blen, moov, len, moovAt);
            if (t)
            {
                fprintf(stderr, "{\"GST_WARNING\":{\"msg\":\"CENC: track %u without fragments, %u samples, encryption info from its moov\"}}\n",
                        t->trackId, t->n);
                g_ptr_array_add(tracks, t);
            }
        }
        p = body + blen;
    }
    g_mutex_lock(&g_lock);
    if (g_tracks)
    {
        g_ptr_array_unref(g_tracks);
    }
    g_tracks = tracks;
    g_mutex_unlock(&g_lock);
}

/* data at file offset OFF: top level boxes followed, the moov collected */
static void MoovData(MoovWatch_t *w, guint64 off, const guint8 *data, gsize len)
{
    while (!w->moov && w->nextTop >= off && w->nextTop + 8 <= off + len)
    {
        const guint8 *h = data + (w->nextTop - off);
        guint64 size = Be32(h);
        if (1 == size)
        {
            if (w->nextTop + 16 > off + len)
            {
                return;
            }
            size = Be64(h + 8);
        }
        if (FOURCC('m', 'o', 'o', 'v') == Be32(h + 4))
        {
            if (size < 16 || size > MOOV_MAX)
            {
                w->done = TRUE;
                return;
            }
            w->moovAt = w->nextTop;
            w->moovSize = size;
            w->moov = g_byte_array_sized_new((guint)size);
            break;
        }
        if (size < 8)
        {
            w->done = TRUE; /* to the end of the file, or broken */
            return;
        }
        w->nextTop += size;
    }
    if (w->moov)
    {
        guint64 have = w->moovAt + w->moov->len;
        if (have >= off && have < off + len)
        {
            gsize from = (gsize)(have - off);
            gsize n = (gsize)MIN((guint64)(len - from), w->moovSize - w->moov->len);
            g_byte_array_append(w->moov, data + from, (guint)n);
        }
        if (w->moov->len == w->moovSize)
        {
            MoovParse(w->moov->data, w->moov->len, w->moovAt);
            g_byte_array_unref(w->moov);
            w->moov = NULL;
            w->done = TRUE;
        }
    }
}

static GstPadProbeReturn MoovProbe(G_GNUC_UNUSED GstPad *pad, GstPadProbeInfo *info, gpointer data)
{
    MoovWatch_t *w = data;
    GstBuffer *buf = GST_PAD_PROBE_INFO_BUFFER(info);
    GstMapInfo map;
    guint64 off;
    if (w->done)
    {
        return GST_PAD_PROBE_REMOVE;
    }
    if (!buf || !gst_buffer_map(buf, &map, GST_MAP_READ))
    {
        return GST_PAD_PROBE_OK;
    }
    if (info->type & GST_PAD_PROBE_TYPE_PULL)
    {
        off = info->offset; /* pull mode: the range qtdemux asked for */
    }
    else
    {
        off = GST_BUFFER_OFFSET_IS_VALID(buf) ? GST_BUFFER_OFFSET(buf) : w->pos;
    }
    w->pos = off + map.size;
    MoovData(w, off, map.data, map.size);
    gst_buffer_unmap(buf, &map);
    return w->done ? GST_PAD_PROBE_REMOVE : GST_PAD_PROBE_OK;
}

static void WatchFree(gpointer p)
{
    MoovWatch_t *w = p;
    if (w->moov)
    {
        g_byte_array_unref(w->moov);
    }
    g_free(w);
}

/* a qtdemux was added: only with keys, the tables of the stream before go */
void CencMoovWatch(GstElement *qtdemux)
{
    g_autoptr(GstPad) sink = NULL;
    if (!CencHaveKeys())
    {
        return;
    }
    g_mutex_lock(&g_lock);
    if (g_tracks)
    {
        g_ptr_array_unref(g_tracks);
        g_tracks = NULL;
    }
    g_mutex_unlock(&g_lock);
    sink = gst_element_get_static_pad(qtdemux, "sink");
    if (sink)
    {
        gst_pad_add_probe(sink, GST_PAD_PROBE_TYPE_BUFFER | GST_PAD_PROBE_TYPE_PULL | GST_PAD_PROBE_TYPE_PUSH,
                          MoovProbe, g_new0(MoovWatch_t, 1), WatchFree);
    }
}

/*
 * The encryption of a sample of track TRACK_ID with decode time DTS and
 * SIZE: KID, IV, scheme and (with subsamples) the map, copied out. HINT: the
 * index after the last sample found. FALSE when the moov had none for it.
 */
gboolean CencMoovSample(guint trackId, GstClockTime dts, gsize size, guint *hint, CencMoovSample_t *out)
{
    gboolean found = FALSE;
    guint i;
    g_mutex_lock(&g_lock);
    for (i = 0; g_tracks && i < g_tracks->len && !found; ++i)
    {
        const CencTrack_t *t = g_ptr_array_index(g_tracks, i);
        guint idx = G_MAXUINT, lo = 0, hi, k;
        if (t->trackId != trackId)
        {
            continue;
        }
        if (*hint < t->n && t->size[*hint] == size && (!GST_CLOCK_TIME_IS_VALID(dts) || t->dtsNs[*hint] == dts))
        {
            idx = *hint;
        }
        else if (GST_CLOCK_TIME_IS_VALID(dts))
        {
            /* the last sample at or before DTS, then the nearest one of
             * this size (gapless audio: the times are shifted) */
            hi = t->n;
            while (lo + 1 < hi)
            {
                guint mid = (lo + hi) / 2;
                if (t->dtsNs[mid] <= dts)
                {
                    lo = mid;
                }
                else
                {
                    hi = mid;
                }
            }
            for (k = 0; k < 16 && G_MAXUINT == idx; ++k)
            {
                if (lo + k < t->n && t->size[lo + k] == size)
                {
                    idx = lo + k;
                }
                else if (k && lo >= k && t->size[lo - k] == size)
                {
                    idx = lo - k;
                }
            }
        }
        if (G_MAXUINT == idx)
        {
            break;
        }
        *hint = idx + 1;
        memset(out, 0, sizeof(*out));
        out->cbcs = t->cbcs;
        out->crypt = t->crypt;
        out->skip = t->skip;
        memcpy(out->kid, t->kid, 16);
        {
            const guint8 *e = t->aux + t->auxOff[idx];
            gsize len = t->auxLen[idx];
            if (t->ivSize && len >= t->ivSize)
            {
                memcpy(out->iv, e, t->ivSize); /* 8 bytes: the rest 0 */
            }
            else
            {
                memcpy(out->iv, t->constIv, 16);
            }
            if (t->subsamples && len >= t->ivSize + 2)
            {
                guint n = ((guint)e[t->ivSize] << 8) | e[t->ivSize + 1];
                if (len >= t->ivSize + 2 + (gsize)n * 6)
                {
                    out->nsub = n;
                    out->subs = g_malloc((gsize)n * 6 + 1);
                    memcpy(out->subs, e + t->ivSize + 2, (gsize)n * 6);
                }
            }
        }
        found = TRUE;
    }
    g_mutex_unlock(&g_lock);
    return found;
}
