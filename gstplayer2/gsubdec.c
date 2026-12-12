/*
 * Picture subtitles to RGBA rectangles: Blu-ray PGS (HDMV presentation
 * graphics), DVB subtitles (ETSI EN 300 743) and DVD sub-pictures (SPU).
 * GStreamer has no decoder for PGS / DVB that gives the pictures out (only
 * overlays on software video), the receiver's video is decoded in hardware.
 */
#include <stdlib.h>
#include <string.h>

#include "gsubdec.h"

#define PGS_MAX_OBJECTS 64
#define PGS_MAX_SIZE 4096
#define DVB_MAX_REGIONS 16
#define DVB_MAX_REGION_OBJECTS 32
#define DVB_MAX_CLUTS 16
#define DVB_MAX_SIZE 4096
/* the pixels of all rectangles of one page (one object can be on a page
 * several times) */
#define PAGE_MAX_PIXELS ((guint64)4096 * 4096)

static guint BE16(const guint8 *p)
{
    return ((guint)p[0] << 8) | p[1];
}

static guint BE24(const guint8 *p)
{
    return ((guint)p[0] << 16) | ((guint)p[1] << 8) | p[2];
}

static guint8 Clamp8(int v)
{
    return v < 0 ? 0 : v > 255 ? 255 : (guint8)v;
}

void GsubYuvToRgb(int y, int cb, int cr, gboolean bt709, guint8 rgb[3])
{
    int yc = (y - 16) * 1192 + 512;
    cb -= 128;
    cr -= 128;
    if (bt709)
    {
        rgb[0] = Clamp8((yc + 1836 * cr) >> 10);
        rgb[1] = Clamp8((yc - 546 * cr - 218 * cb) >> 10);
        rgb[2] = Clamp8((yc + 2163 * cb) >> 10);
    }
    else
    {
        rgb[0] = Clamp8((yc + 1634 * cr) >> 10);
        rgb[1] = Clamp8((yc - 832 * cr - 401 * cb) >> 10);
        rgb[2] = Clamp8((yc + 2066 * cb) >> 10);
    }
}

/* ---- pages ---- */

static void PageInit(GsubPage *page, int w, int h, gint64 start, gint64 end)
{
    memset(page, 0, sizeof(*page));
    page->canvasW = w;
    page->canvasH = h;
    page->startMs = start;
    page->endMs = end;
}

static void PageClear(GsubPage *page)
{
    int i;
    for (i = 0; i < page->n; ++i)
    {
        g_free(page->r[i].rgba);
    }
    page->n = 0;
}

/* the part of the picture that is not transparent, as a rectangle of the
 * page (rgba is taken over); nothing visible: dropped */
static void PageAddCropped(GsubPage *page, int x, int y, int w, int h, guint8 *rgba)
{
    int x0 = w, y0 = h, x1 = -1, y1 = -1;
    int i, j;
    for (j = 0; j < h; ++j)
    {
        const guint8 *row = rgba + (gsize)j * w * 4;
        for (i = 0; i < w; ++i)
        {
            if (row[i * 4 + 3])
            {
                if (i < x0) x0 = i;
                if (i > x1) x1 = i;
                if (j < y0) y0 = j;
                y1 = j;
            }
        }
    }
    if (x1 < 0 || page->n >= GSUB_MAX_RECTS)
    {
        g_free(rgba);
        return;
    }
    if (x0 > 0 || y0 > 0 || x1 < w - 1 || y1 < h - 1)
    {
        int cw = x1 - x0 + 1, ch = y1 - y0 + 1;
        guint8 *out = g_malloc((gsize)cw * ch * 4);
        for (j = 0; j < ch; ++j)
        {
            memcpy(out + (gsize)j * cw * 4, rgba + ((gsize)(y0 + j) * w + x0) * 4, (gsize)cw * 4);
        }
        g_free(rgba);
        rgba = out;
        x += x0;
        y += y0;
        w = cw;
        h = ch;
    }
    page->r[page->n].x = x;
    page->r[page->n].y = y;
    page->r[page->n].w = w;
    page->r[page->n].h = h;
    page->r[page->n].rgba = rgba;
    page->n++;
}

/* ---- PGS ---- */

typedef struct
{
    guint16 id;
    gboolean used;
    int w, h;
    guint8 *rle;
    gsize len, want, size;
} PgsObject;

typedef struct
{
    guint16 objectId;
    gboolean cropped;
    int x, y, cx, cy, cw, ch;
} PgsComp;

typedef struct
{
    guint8 pal[8][256][4];
    PgsObject obj[PGS_MAX_OBJECTS];
    gboolean havePcs;
    int w, h;
    guint8 paletteId;
    int nComp;
    PgsComp comp[GSUB_MAX_RECTS];
    gint64 pts;
} Pgs;

static void PgsReset(Pgs *s, gboolean all)
{
    int i;
    for (i = 0; i < PGS_MAX_OBJECTS; ++i)
    {
        g_free(s->obj[i].rle);
    }
    memset(s->obj, 0, sizeof(s->obj));
    memset(s->pal, 0, sizeof(s->pal));
    s->havePcs = FALSE;
    s->nComp = 0;
    if (all)
    {
        s->w = s->h = 0;
    }
}

static PgsObject *PgsFind(Pgs *s, guint16 id, gboolean create)
{
    int i;
    for (i = 0; i < PGS_MAX_OBJECTS; ++i)
    {
        if (s->obj[i].used && s->obj[i].id == id)
        {
            return &s->obj[i];
        }
    }
    for (i = 0; create && i < PGS_MAX_OBJECTS; ++i)
    {
        if (!s->obj[i].used)
        {
            s->obj[i].used = TRUE;
            s->obj[i].id = id;
            return &s->obj[i];
        }
    }
    return NULL;
}

/* run-length coded palette indices, line by line */
static void PgsRle(const guint8 *p, gsize len, int w, int h, guint8 *out)
{
    int x = 0, y = 0;
    gsize i = 0;
    while (i < len && y < h)
    {
        guint8 b = p[i++];
        int run = 1;
        guint8 color = b;
        if (0 == b)
        {
            guint8 f;
            if (i >= len) break;
            f = p[i++];
            if (0 == f)
            {
                x = 0;
                ++y;
                continue;
            }
            run = f & 0x3f;
            if (f & 0x40)
            {
                if (i >= len) break;
                run = (run << 8) | p[i++];
            }
            color = 0;
            if (f & 0x80)
            {
                if (i >= len) break;
                color = p[i++];
            }
        }
        if (run > w - x) run = w - x;
        if (run > 0)
        {
            memset(out + (gsize)y * w + x, color, (gsize)run);
            x += run;
        }
    }
}

static void PgsRender(Pgs *s, GsubPageFunc func, void *user)
{
    GsubPage page;
    guint64 pixels = 0;
    int i, j;
    PageInit(&page, s->w, s->h, s->pts, -1);
    for (i = 0; i < s->nComp; ++i)
    {
        const PgsComp *c = &s->comp[i];
        PgsObject *o = PgsFind(s, c->objectId, FALSE);
        guint8 *idx, *rgba;
        int x0 = 0, y0 = 0, w, h, xx, yy;
        if (!o || !o->rle || o->w <= 0 || o->h <= 0)
        {
            continue;
        }
        /* the same object again (and the same part of it): once */
        for (j = 0; j < i; ++j)
        {
            const PgsComp *e = &s->comp[j];
            if (e->objectId == c->objectId && e->cropped == c->cropped &&
                (!c->cropped || (e->cx == c->cx && e->cy == c->cy && e->cw == c->cw && e->ch == c->ch)))
            {
                break;
            }
        }
        if (j < i)
        {
            continue;
        }
        w = o->w;
        h = o->h;
        if (c->cropped)
        {
            x0 = MIN(c->cx, o->w);
            y0 = MIN(c->cy, o->h);
            w = MIN(c->cw, o->w - x0);
            h = MIN(c->ch, o->h - y0);
        }
        if (w <= 0 || h <= 0 || pixels + (guint64)w * h > PAGE_MAX_PIXELS)
        {
            continue;
        }
        pixels += (guint64)w * h;
        idx = g_malloc((gsize)o->w * o->h);
        memset(idx, 0, (gsize)o->w * o->h);
        PgsRle(o->rle, o->len, o->w, o->h, idx);
        rgba = g_malloc((gsize)w * h * 4);
        for (yy = 0; yy < h; ++yy)
        {
            for (xx = 0; xx < w; ++xx)
            {
                memcpy(rgba + ((gsize)yy * w + xx) * 4, s->pal[s->paletteId & 7][idx[(gsize)(y0 + yy) * o->w + x0 + xx]], 4);
            }
        }
        g_free(idx);
        PageAddCropped(&page, c->x, c->y, w, h, rgba);
    }
    func(&page, user);
    PageClear(&page);
}

static void PgsSegment(Pgs *s, guint8 type, const guint8 *p, gsize len, gint64 pts, GsubPageFunc func, void *user)
{
    switch (type)
    {
    case 0x16: /* presentation composition */
    {
        int n, i;
        gsize off = 11;
        if (len < 11) return;
        if (p[7] & 0x80)
        {
            /* epoch start: objects and palettes are new */
            PgsReset(s, FALSE);
        }
        s->w = (int)BE16(p);
        s->h = (int)BE16(p + 2);
        s->paletteId = p[9];
        n = p[10];
        s->nComp = 0;
        for (i = 0; i < n && off + 8 <= len; ++i)
        {
            PgsComp c;
            memset(&c, 0, sizeof(c));
            c.objectId = (guint16)BE16(p + off);
            c.cropped = (p[off + 3] & 0x80) != 0;
            c.x = (int)BE16(p + off + 4);
            c.y = (int)BE16(p + off + 6);
            off += 8;
            if (c.cropped)
            {
                if (off + 8 > len) break;
                c.cx = (int)BE16(p + off);
                c.cy = (int)BE16(p + off + 2);
                c.cw = (int)BE16(p + off + 4);
                c.ch = (int)BE16(p + off + 6);
                off += 8;
            }
            if (s->nComp < GSUB_MAX_RECTS)
            {
                s->comp[s->nComp++] = c;
            }
        }
        s->havePcs = TRUE;
        s->pts = pts;
        break;
    }
    case 0x14: /* palette definition */
    {
        gsize off;
        /* FFmpeg: BT.709 for HD, BT.601 for SD */
        gboolean bt709 = s->h <= 0 || s->h > 576;
        if (len < 2) return;
        for (off = 2; off + 5 <= len; off += 5)
        {
            guint8 *e = s->pal[p[0] & 7][p[off]];
            GsubYuvToRgb(p[off + 1], p[off + 3], p[off + 2], bt709, e);
            e[3] = p[off + 4];
        }
        break;
    }
    case 0x15: /* object definition, the RLE data maybe in several parts */
    {
        PgsObject *o;
        if (len < 4) return;
        o = PgsFind(s, (guint16)BE16(p), TRUE);
        if (!o) return;
        if (p[3] & 0x80)
        {
            guint dataLen;
            if (len < 11) return;
            dataLen = BE24(p + 4);
            o->w = (int)BE16(p + 7);
            o->h = (int)BE16(p + 9);
            if (o->w > PGS_MAX_SIZE || o->h > PGS_MAX_SIZE || dataLen < 4)
            {
                o->w = o->h = 0;
                return;
            }
            g_free(o->rle);
            /* at most what the RLE of w x h can take (4 bytes a pixel, an
             * end of line), not the 16 MiB the field allows; the buffer
             * grows with the data that comes */
            o->want = MIN((gsize)dataLen - 4, (gsize)o->w * o->h * 4 + (gsize)o->h * 2 + 1024);
            o->size = MIN(o->want, (gsize)65536);
            o->rle = g_malloc(o->size ? o->size : 1);
            o->len = 0;
            p += 11;
            len -= 11;
        }
        else
        {
            p += 4;
            len -= 4;
        }
        if (o->rle && o->len < o->want)
        {
            gsize n = MIN(len, o->want - o->len);
            if (o->len + n > o->size)
            {
                o->size = MIN(MAX(o->size * 2, o->len + n), o->want);
                o->rle = g_realloc(o->rle, o->size);
            }
            memcpy(o->rle + o->len, p, n);
            o->len += n;
        }
        break;
    }
    case 0x80: /* end of the display set */
        if (s->havePcs)
        {
            PgsRender(s, func, user);
            s->havePcs = FALSE;
        }
        break;
    default: /* 0x17 window definition: the windows are not needed */
        break;
    }
}

static void PgsFeed(Pgs *s, const guint8 *p, gsize len, gint64 pts, GsubPageFunc func, void *user)
{
    while (len >= 3)
    {
        gsize segLen;
        if ('P' == p[0] && 'G' == p[1] && len >= 13)
        {
            /* .sup: "PG", PTS, DTS before each segment */
            p += 10;
            len -= 10;
            continue;
        }
        segLen = BE16(p + 1);
        if (3 + segLen > len)
        {
            break;
        }
        PgsSegment(s, p[0], p + 3, segLen, pts, func, user);
        p += 3 + segLen;
        len -= 3 + segLen;
    }
}

/* ---- DVB ---- */

typedef struct
{
    guint8 id;
    gboolean used;
    guint8 c2[4][4];
    guint8 c4[16][4];
    guint8 c8[256][4];
} DvbClut;

typedef struct
{
    guint16 objectId;
    int x, y;
} DvbRegionObject;

typedef struct
{
    guint8 id;
    gboolean used;
    int w, h, depth; /* depth 1 = 2 bit, 2 = 4 bit, 3 = 8 bit */
    guint8 clutId;
    guint8 *pix;
    int nObj;
    DvbRegionObject obj[DVB_MAX_REGION_OBJECTS];
} DvbRegion;

typedef struct
{
    guint8 regionId;
    int x, y;
} DvbPageRegion;

typedef struct
{
    int w, h;
    DvbClut def;
    DvbClut clut[DVB_MAX_CLUTS];
    DvbRegion region[DVB_MAX_REGIONS];
    int nPage;
    DvbPageRegion page[DVB_MAX_REGIONS];
    gboolean havePage;
    gint64 pts;
} Dvb;

static void SetRgba(guint8 *e, int r, int g, int b, int a)
{
    e[0] = (guint8)r;
    e[1] = (guint8)g;
    e[2] = (guint8)b;
    e[3] = (guint8)a;
}

/* the default CLUTs of EN 300 743 (as FFmpeg's dvbsubdec) */
static void DvbDefaultClut(DvbClut *c)
{
    int i;
    memset(c, 0, sizeof(*c));
    SetRgba(c->c2[1], 255, 255, 255, 255);
    SetRgba(c->c2[2], 0, 0, 0, 255);
    SetRgba(c->c2[3], 127, 127, 127, 255);
    for (i = 1; i < 16; ++i)
    {
        int v = i < 8 ? 255 : 127;
        SetRgba(c->c4[i], (i & 1) ? v : 0, (i & 2) ? v : 0, (i & 4) ? v : 0, 255);
    }
    for (i = 1; i < 256; ++i)
    {
        int r, g, b, a = 255;
        if (i < 8)
        {
            SetRgba(c->c8[i], (i & 1) ? 255 : 0, (i & 2) ? 255 : 0, (i & 4) ? 255 : 0, 63);
            continue;
        }
        switch (i & 0x88)
        {
        case 0x00:
        case 0x08:
            r = ((i & 1) ? 85 : 0) + ((i & 0x10) ? 170 : 0);
            g = ((i & 2) ? 85 : 0) + ((i & 0x20) ? 170 : 0);
            b = ((i & 4) ? 85 : 0) + ((i & 0x40) ? 170 : 0);
            a = (i & 0x08) ? 127 : 255;
            break;
        case 0x80:
            r = 127 + ((i & 1) ? 43 : 0) + ((i & 0x10) ? 85 : 0);
            g = 127 + ((i & 2) ? 43 : 0) + ((i & 0x20) ? 85 : 0);
            b = 127 + ((i & 4) ? 43 : 0) + ((i & 0x40) ? 85 : 0);
            break;
        default:
            r = ((i & 1) ? 43 : 0) + ((i & 0x10) ? 85 : 0);
            g = ((i & 2) ? 43 : 0) + ((i & 0x20) ? 85 : 0);
            b = ((i & 4) ? 43 : 0) + ((i & 0x40) ? 85 : 0);
            break;
        }
        SetRgba(c->c8[i], r, g, b, a);
    }
}

/* all: the display definition too (it comes before the page composition
 * of an acquisition point, which keeps it) */
static void DvbReset(Dvb *s, gboolean all)
{
    int i;
    for (i = 0; i < DVB_MAX_REGIONS; ++i)
    {
        g_free(s->region[i].pix);
    }
    memset(s->region, 0, sizeof(s->region));
    memset(s->clut, 0, sizeof(s->clut));
    s->nPage = 0;
    s->havePage = FALSE;
    if (all)
    {
        /* SD without a display definition */
        s->w = 720;
        s->h = 576;
    }
}

static DvbRegion *DvbFindRegion(Dvb *s, guint8 id, gboolean create)
{
    int i;
    for (i = 0; i < DVB_MAX_REGIONS; ++i)
    {
        if (s->region[i].used && s->region[i].id == id)
        {
            return &s->region[i];
        }
    }
    for (i = 0; create && i < DVB_MAX_REGIONS; ++i)
    {
        if (!s->region[i].used)
        {
            s->region[i].used = TRUE;
            s->region[i].id = id;
            return &s->region[i];
        }
    }
    return NULL;
}

static DvbClut *DvbFindClut(Dvb *s, guint8 id, gboolean create)
{
    int i;
    for (i = 0; i < DVB_MAX_CLUTS; ++i)
    {
        if (s->clut[i].used && s->clut[i].id == id)
        {
            return &s->clut[i];
        }
    }
    for (i = 0; create && i < DVB_MAX_CLUTS; ++i)
    {
        if (!s->clut[i].used)
        {
            s->clut[i] = s->def;
            s->clut[i].used = TRUE;
            s->clut[i].id = id;
            return &s->clut[i];
        }
    }
    return NULL;
}

typedef struct
{
    const guint8 *p;
    gsize len;
    gsize bit;
} Bits;

static int GetBits(Bits *b, int n)
{
    int v = 0;
    while (n--)
    {
        gsize byte = b->bit >> 3;
        if (byte >= b->len)
        {
            return -1;
        }
        v = (v << 1) | ((b->p[byte] >> (7 - (b->bit & 7))) & 1);
        b->bit++;
    }
    return v;
}

typedef struct
{
    DvbRegion *r;
    int x, y;
    guint8 map24[4];
    guint8 map28[4];
    guint8 map48[16];
} DvbDraw;

static void DvbPut(DvbDraw *d, int run, int code, int bits)
{
    DvbRegion *r = d->r;
    guint8 v = (guint8)code;
    if (2 == bits)
    {
        v = 2 == r->depth ? d->map24[code & 3] : 3 == r->depth ? d->map28[code & 3] : (guint8)code;
    }
    else if (4 == bits)
    {
        v = 3 == r->depth ? d->map48[code & 15] : 1 == r->depth ? (guint8)(code >> 2) : (guint8)code;
    }
    else if (r->depth < 3)
    {
        v = (guint8)(code & (1 == r->depth ? 3 : 15));
    }
    if (run <= 0)
    {
        return;
    }
    /* the part of the run inside the region at once */
    if (d->y >= 0 && d->y < r->h && d->x < r->w && d->x + run > 0)
    {
        int x0 = MAX(d->x, 0), x1 = MIN(d->x + run, r->w);
        memset(r->pix + (gsize)d->y * r->w + x0, v, (gsize)(x1 - x0));
    }
    d->x += run;
}

/* one pixel code string; the bytes it took */
static gsize DvbString(DvbDraw *d, const guint8 *p, gsize len, int bits)
{
    Bits b = { p, len, 0 };
    for (;;)
    {
        int c = GetBits(&b, bits), run;
        if (c < 0) break;
        if (c)
        {
            DvbPut(d, 1, c, bits);
            continue;
        }
        if (2 == bits)
        {
            if (1 == GetBits(&b, 1))
            {
                run = GetBits(&b, 3) + 3;
                DvbPut(d, run, GetBits(&b, 2), 2);
            }
            else if (1 == GetBits(&b, 1))
            {
                DvbPut(d, 1, 0, 2);
            }
            else
            {
                int s3 = GetBits(&b, 2);
                if (s3 <= 0) break;
                if (1 == s3)
                {
                    DvbPut(d, 2, 0, 2);
                }
                else
                {
                    run = 2 == s3 ? GetBits(&b, 4) + 12 : GetBits(&b, 8) + 29;
                    DvbPut(d, run, GetBits(&b, 2), 2);
                }
            }
        }
        else if (4 == bits)
        {
            if (0 == GetBits(&b, 1))
            {
                run = GetBits(&b, 3);
                if (run <= 0) break;
                DvbPut(d, run + 2, 0, 4);
            }
            else if (0 == GetBits(&b, 1))
            {
                run = GetBits(&b, 2) + 4;
                DvbPut(d, run, GetBits(&b, 4), 4);
            }
            else
            {
                int s3 = GetBits(&b, 2);
                if (s3 < 0) break;
                if (s3 < 2)
                {
                    DvbPut(d, s3 + 1, 0, 4);
                }
                else
                {
                    run = 2 == s3 ? GetBits(&b, 4) + 9 : GetBits(&b, 8) + 25;
                    DvbPut(d, run, GetBits(&b, 4), 4);
                }
            }
        }
        else
        {
            if (0 == GetBits(&b, 1))
            {
                run = GetBits(&b, 7);
                if (run <= 0) break;
                DvbPut(d, run, 0, 8);
            }
            else
            {
                run = GetBits(&b, 7);
                DvbPut(d, run, GetBits(&b, 8), 8);
            }
        }
    }
    return MIN((b.bit + 7) >> 3, len);
}

/* the pixel data of one field into a region, lines y0, y0 + 2, ... */
static void DvbField(DvbRegion *r, const guint8 *p, gsize len, int x0, int y0)
{
    static const guint8 map24[4] = { 0, 7, 8, 15 };
    static const guint8 map28[4] = { 0x00, 0x77, 0x88, 0xff };
    DvbDraw d;
    gsize i = 0;
    int k;
    d.r = r;
    d.x = x0;
    d.y = y0;
    memcpy(d.map24, map24, 4);
    memcpy(d.map28, map28, 4);
    for (k = 0; k < 16; ++k)
    {
        d.map48[k] = (guint8)(k * 0x11);
    }
    while (i < len)
    {
        guint8 type = p[i++];
        switch (type)
        {
        case 0x10:
        case 0x11:
        case 0x12:
            i += DvbString(&d, p + i, len - i, 0x10 == type ? 2 : 0x11 == type ? 4 : 8);
            break;
        case 0x20:
            if (i + 2 > len) return;
            d.map24[0] = p[i] >> 4;
            d.map24[1] = p[i] & 15;
            d.map24[2] = p[i + 1] >> 4;
            d.map24[3] = p[i + 1] & 15;
            i += 2;
            break;
        case 0x21:
            if (i + 4 > len) return;
            memcpy(d.map28, p + i, 4);
            i += 4;
            break;
        case 0x22:
            if (i + 8 > len) return;
            for (k = 0; k < 16; ++k)
            {
                d.map48[k] = (k & 1) ? (p[i + k / 2] & 15) : (p[i + k / 2] >> 4);
            }
            i += 8;
            break;
        case 0xf0:
            d.x = x0;
            d.y += 2;
            break;
        default:
            return;
        }
    }
}

static void DvbObject(Dvb *s, const guint8 *p, gsize len)
{
    guint16 id;
    gsize topLen, botLen;
    const guint8 *top, *bot;
    int i, k;
    if (len < 7) return;
    id = (guint16)BE16(p);
    if (0 != ((p[2] >> 2) & 3))
    {
        /* coded as a character string: not supported (as FFmpeg) */
        return;
    }
    topLen = BE16(p + 3);
    botLen = BE16(p + 5);
    top = p + 7;
    if (7 + topLen + botLen > len)
    {
        return;
    }
    bot = botLen ? top + topLen : top;
    if (!botLen) botLen = topLen;
    for (i = 0; i < DVB_MAX_REGIONS; ++i)
    {
        DvbRegion *r = &s->region[i];
        if (!r->used || !r->pix) continue;
        for (k = 0; k < r->nObj; ++k)
        {
            if (r->obj[k].objectId == id)
            {
                DvbField(r, top, topLen, r->obj[k].x, r->obj[k].y);
                DvbField(r, bot, botLen, r->obj[k].x, r->obj[k].y + 1);
            }
        }
    }
}

static void DvbRegionSegment(Dvb *s, const guint8 *p, gsize len)
{
    DvbRegion *r;
    int w, h;
    gsize off = 10;
    if (len < 10) return;
    r = DvbFindRegion(s, p[0], TRUE);
    if (!r) return;
    w = (int)BE16(p + 2);
    h = (int)BE16(p + 4);
    if (w <= 0 || h <= 0 || w > DVB_MAX_SIZE || h > DVB_MAX_SIZE) return;
    if (!r->pix || w != r->w || h != r->h)
    {
        g_free(r->pix);
        r->pix = g_malloc0((gsize)w * h);
        r->w = w;
        r->h = h;
    }
    r->depth = (p[6] >> 2) & 7;
    if (r->depth < 1 || r->depth > 3) r->depth = 2;
    r->clutId = p[7];
    if (p[1] & 0x08)
    {
        /* the fill flag: the background of its depth */
        int code = 3 == r->depth ? p[8] : 2 == r->depth ? (p[9] >> 4) : ((p[9] >> 2) & 3);
        memset(r->pix, code, (gsize)w * h);
    }
    r->nObj = 0;
    while (off + 6 <= len)
    {
        int type = p[off + 2] >> 6, k = 0;
        /* an object once a region (DvbObject draws each entry) */
        while (k < r->nObj && (guint)r->obj[k].objectId != BE16(p + off))
        {
            ++k;
        }
        if (k == r->nObj && r->nObj < DVB_MAX_REGION_OBJECTS)
        {
            r->obj[r->nObj].objectId = (guint16)BE16(p + off);
            r->obj[r->nObj].x = (int)(BE16(p + off + 2) & 0xfff);
            r->obj[r->nObj].y = (int)(BE16(p + off + 4) & 0xfff);
            r->nObj++;
        }
        off += (1 == type || 2 == type) ? 8 : 6;
    }
}

static void DvbClutSegment(Dvb *s, const guint8 *p, gsize len)
{
    DvbClut *c;
    gsize off = 2;
    if (len < 2) return;
    c = DvbFindClut(s, p[0], TRUE);
    if (!c) return;
    while (off + 2 <= len)
    {
        guint8 entry = p[off], flags = p[off + 1];
        int y, cr, cb, t;
        guint8 e[4];
        if (flags & 1)
        {
            if (off + 6 > len) break;
            y = p[off + 2];
            cr = p[off + 3];
            cb = p[off + 4];
            t = p[off + 5];
            off += 6;
        }
        else
        {
            guint v;
            if (off + 4 > len) break;
            v = BE16(p + off + 2);
            y = (int)((v >> 10) << 2);
            cr = (int)(((v >> 6) & 15) << 4);
            cb = (int)(((v >> 2) & 15) << 4);
            t = (int)((v & 3) << 6);
            off += 4;
        }
        if (0 == y)
        {
            /* Y 0: fully transparent */
            memset(e, 0, 4);
        }
        else
        {
            GsubYuvToRgb(y, cb, cr, FALSE, e);
            e[3] = (guint8)(255 - t);
        }
        if ((flags & 0x80) && entry < 4) memcpy(c->c2[entry], e, 4);
        if ((flags & 0x40) && entry < 16) memcpy(c->c4[entry], e, 4);
        if (flags & 0x20) memcpy(c->c8[entry], e, 4);
    }
}

static void DvbRender(Dvb *s, GsubPageFunc func, void *user)
{
    GsubPage page;
    guint64 pixels = 0;
    int i, j;
    PageInit(&page, s->w, s->h, s->pts, -1);
    for (i = 0; i < s->nPage; ++i)
    {
        DvbRegion *r = DvbFindRegion(s, s->page[i].regionId, FALSE);
        DvbClut *c;
        guint8 *rgba;
        gsize k, n;
        if (!r || !r->pix) continue;
        /* a region once a page, the pixels of a page limited */
        j = 0;
        while (j < i && s->page[j].regionId != s->page[i].regionId)
        {
            ++j;
        }
        if (j < i || pixels + (guint64)r->w * r->h > PAGE_MAX_PIXELS) continue;
        pixels += (guint64)r->w * r->h;
        c = DvbFindClut(s, r->clutId, FALSE);
        if (!c) c = &s->def;
        n = (gsize)r->w * r->h;
        rgba = g_malloc(n * 4);
        for (k = 0; k < n; ++k)
        {
            guint8 v = r->pix[k];
            memcpy(rgba + k * 4, 1 == r->depth ? c->c2[v & 3] : 2 == r->depth ? c->c4[v & 15] : c->c8[v], 4);
        }
        PageAddCropped(&page, s->page[i].x, s->page[i].y, r->w, r->h, rgba);
    }
    func(&page, user);
    PageClear(&page);
}

static void DvbFeed(Dvb *s, const guint8 *p, gsize len, gint64 pts, GsubPageFunc func, void *user)
{
    if (len >= 2 && 0x20 == p[0] && 0x00 == p[1])
    {
        /* PES: data_identifier, subtitle_stream_id */
        p += 2;
        len -= 2;
    }
    while (len >= 6 && 0x0f == p[0])
    {
        guint8 type = p[1];
        gsize segLen = BE16(p + 4);
        const guint8 *seg = p + 6;
        if (6 + segLen > len) break;
        switch (type)
        {
        case 0x10: /* page composition */
        {
            gsize off;
            int state;
            if (segLen < 2) break;
            if (s->havePage)
            {
                /* no end of display set before it */
                DvbRender(s, func, user);
            }
            state = (seg[1] >> 2) & 3;
            if (1 == state || 2 == state)
            {
                /* acquisition point / mode change: everything is sent again */
                DvbReset(s, FALSE);
            }
            s->nPage = 0;
            for (off = 2; off + 6 <= segLen && s->nPage < DVB_MAX_REGIONS; off += 6)
            {
                s->page[s->nPage].regionId = seg[off];
                s->page[s->nPage].x = (int)BE16(seg + off + 2);
                s->page[s->nPage].y = (int)BE16(seg + off + 4);
                s->nPage++;
            }
            s->havePage = TRUE;
            s->pts = pts;
            break;
        }
        case 0x11:
            DvbRegionSegment(s, seg, segLen);
            break;
        case 0x12:
            DvbClutSegment(s, seg, segLen);
            break;
        case 0x13:
            DvbObject(s, seg, segLen);
            break;
        case 0x14: /* display definition */
            if (segLen >= 5)
            {
                s->w = (int)BE16(seg + 1) + 1;
                s->h = (int)BE16(seg + 3) + 1;
            }
            break;
        case 0x80: /* end of the display set */
            if (s->havePage)
            {
                DvbRender(s, func, user);
                s->havePage = FALSE;
            }
            break;
        default:
            break;
        }
        p += 6 + segLen;
        len -= 6 + segLen;
    }
}

/* ---- DVD ---- */

typedef struct
{
    guint8 *buf;
    gsize len, want;
    gint64 pts;
    guint32 clut[16];
    gboolean haveClut;
    int w, h;
} Dvd;

static int Nibble(const guint8 *p, gsize len, gsize *pos)
{
    gsize b = *pos >> 1;
    int v;
    if (b >= len) return -1;
    v = (*pos & 1) ? (p[b] & 15) : (p[b] >> 4);
    (*pos)++;
    return v;
}

static void DvdField(const guint8 *p, gsize len, gsize start, int w, int h, int field, guint8 *out)
{
    gsize pos = start * 2;
    int y;
    for (y = field; y < h; y += 2)
    {
        int x = 0;
        while (x < w)
        {
            int v = Nibble(p, len, &pos), t, run;
            if (v < 0) return;
            if (v < 0x4)
            {
                if ((t = Nibble(p, len, &pos)) < 0) return;
                v = (v << 4) | t;
                if (v < 0x10)
                {
                    if ((t = Nibble(p, len, &pos)) < 0) return;
                    v = (v << 4) | t;
                    if (v < 0x40)
                    {
                        if ((t = Nibble(p, len, &pos)) < 0) return;
                        v = (v << 4) | t;
                    }
                }
            }
            run = v >> 2;
            if (0 == run || run > w - x) run = w - x;
            memset(out + (gsize)y * w + x, v & 3, (gsize)run);
            x += run;
        }
        if (pos & 1) pos++;
    }
}

static void DvdPacket(Dvd *s, const guint8 *p, gsize n, GsubPageFunc func, void *user)
{
    gsize off, prev = (gsize)-1;
    int guard = 0;
    gint64 start = -1, stop = -1;
    guint8 col[4] = { 0, 1, 2, 3 }, alpha[4] = { 0, 15, 15, 15 };
    int x1 = 0, x2 = -1, y1 = 0, y2 = -1;
    gsize off1 = 0, off2 = 0;
    gboolean haveOffsets = FALSE;
    if (n < 4) return;
    off = BE16(p + 2);
    while (off + 4 <= n && off != prev && guard++ < 32)
    {
        guint date = BE16(p + off);
        gsize next = BE16(p + off + 2), i = off + 4;
        gboolean end = FALSE;
        while (i < n && !end)
        {
            guint8 cmd = p[i++];
            switch (cmd)
            {
            case 0x00:
            case 0x01:
                start = (gint64)(date << 10) / 90;
                break;
            case 0x02:
                stop = (gint64)(date << 10) / 90;
                break;
            case 0x03:
                if (i + 2 > n) return;
                col[3] = p[i] >> 4;
                col[2] = p[i] & 15;
                col[1] = p[i + 1] >> 4;
                col[0] = p[i + 1] & 15;
                i += 2;
                break;
            case 0x04:
                if (i + 2 > n) return;
                alpha[3] = p[i] >> 4;
                alpha[2] = p[i] & 15;
                alpha[1] = p[i + 1] >> 4;
                alpha[0] = p[i + 1] & 15;
                i += 2;
                break;
            case 0x05:
                if (i + 6 > n) return;
                x1 = (p[i] << 4) | (p[i + 1] >> 4);
                x2 = ((p[i + 1] & 15) << 8) | p[i + 2];
                y1 = (p[i + 3] << 4) | (p[i + 4] >> 4);
                y2 = ((p[i + 4] & 15) << 8) | p[i + 5];
                i += 6;
                break;
            case 0x06:
                if (i + 4 > n) return;
                off1 = BE16(p + i);
                off2 = BE16(p + i + 2);
                haveOffsets = TRUE;
                i += 4;
                break;
            case 0xff:
                end = TRUE;
                break;
            default:
                /* unknown command: its length is unknown */
                end = TRUE;
                next = off;
                break;
            }
        }
        prev = off;
        off = next;
    }
    if (start < 0)
    {
        return;
    }
    {
        GsubPage page;
        int w = x2 - x1 + 1, h = y2 - y1 + 1;
        int ch = s->h;
        if (y2 >= ch)
        {
            ch = y2 < 576 ? 576 : y2 + 1;
        }
        PageInit(&page, MAX(s->w, x2 + 1), ch, s->pts < 0 ? -1 : s->pts + start,
                 (s->pts >= 0 && stop > start) ? s->pts + stop : -1);
        if (haveOffsets && w > 0 && h > 0 && w <= 4096 && h <= 4096 && off1 < n && off2 < n)
        {
            guint8 *idx = g_malloc0((gsize)w * h);
            guint8 *rgba = g_malloc((gsize)w * h * 4);
            guint8 pal[4][4];
            gsize k;
            int c;
            DvdField(p, n, off1, w, h, 0, idx);
            DvdField(p, n, off2, w, h, 1, idx);
            for (c = 0; c < 4; ++c)
            {
                if (s->haveClut)
                {
                    guint32 v = s->clut[col[c] & 15];
                    GsubYuvToRgb((int)((v >> 16) & 0xff), (int)(v & 0xff), (int)((v >> 8) & 0xff), FALSE, pal[c]);
                }
                else
                {
                    /* no palette (no IFO / idx): pattern white, the
                     * emphasis colours black / grey */
                    static const guint8 grey[4] = { 0, 255, 0, 128 };
                    pal[c][0] = pal[c][1] = pal[c][2] = grey[c];
                }
                pal[c][3] = (guint8)(alpha[c] * 17);
            }
            for (k = 0; k < (gsize)w * h; ++k)
            {
                memcpy(rgba + k * 4, pal[idx[k] & 3], 4);
            }
            g_free(idx);
            PageAddCropped(&page, x1, y1, w, h, rgba);
        }
        func(&page, user);
        PageClear(&page);
    }
}

static void DvdFeed(Dvd *s, const guint8 *p, gsize len, gint64 pts, GsubPageFunc func, void *user)
{
    while (len > 0)
    {
        gsize n;
        if (0 == s->len)
        {
            if (len < 2) return;
            s->want = BE16(p);
            if (s->want < 4)
            {
                return;
            }
            s->pts = pts;
            g_free(s->buf);
            s->buf = g_malloc(s->want);
        }
        n = MIN(len, s->want - s->len);
        memcpy(s->buf + s->len, p, n);
        s->len += n;
        p += n;
        len -= n;
        if (s->len >= s->want)
        {
            DvdPacket(s, s->buf, s->want, func, user);
            s->len = 0;
            /* the rest of a buffer is padding unless it starts a packet */
            if (len < 4 || BE16(p) < 4)
            {
                return;
            }
        }
    }
}

/* ---- the decoder ---- */

struct GsubDec
{
    GsubCodec codec;
    Pgs pgs;
    Dvb dvb;
    Dvd dvd;
};

GsubDec *GsubDecNew(GsubCodec codec)
{
    GsubDec *d = g_new0(GsubDec, 1);
    d->codec = codec;
    DvbReset(&d->dvb, TRUE);
    DvbDefaultClut(&d->dvb.def);
    d->dvd.w = 720;
    d->dvd.h = 576;
    return d;
}

void GsubDecReset(GsubDec *d)
{
    if (!d) return;
    PgsReset(&d->pgs, TRUE);
    DvbReset(&d->dvb, TRUE);
    d->dvd.len = 0;
}

void GsubDecFree(GsubDec *d)
{
    if (!d) return;
    GsubDecReset(d);
    g_free(d->dvd.buf);
    g_free(d);
}

GsubCodec GsubDecCodec(const GsubDec *d)
{
    return d ? d->codec : GSUB_CODEC_NONE;
}

void GsubDecSetClut(GsubDec *d, const guint32 clut[16])
{
    if (!d) return;
    memcpy(d->dvd.clut, clut, sizeof(d->dvd.clut));
    d->dvd.haveClut = TRUE;
}

void GsubDecSetCanvas(GsubDec *d, int w, int h)
{
    if (!d || w <= 0 || h <= 0) return;
    d->dvd.w = w;
    d->dvd.h = h;
}

gboolean GsubRectToWindow(const GsubPage *page, int i, int winW, int winH, int *x, int *y, int *w, int *h)
{
    const GsubRect *r;
    int cw, ch, k;
    int extW = 0, extH = 0;
    gboolean badW, badH;
    if (!page || i < 0 || i >= page->n || winW <= 0 || winH <= 0)
    {
        return FALSE;
    }
    cw = page->canvasW > 0 ? page->canvasW : winW;
    ch = page->canvasH > 0 ? page->canvasH : winH;
    /* the canvas comes from the stream: kept when it is plausible (a region
     * a few pixels over the edge of a 720 canvas, common in SD DVB, is
     * clipped); one under 64 or smaller than a rectangle on it (a 1x1
     * display definition) gives way to what is on it */
    badW = cw < 64;
    badH = ch < 64;
    for (k = 0; k < page->n; ++k)
    {
        extW = MAX(extW, page->r[k].x + page->r[k].w);
        extH = MAX(extH, page->r[k].y + page->r[k].h);
        badW = badW || page->r[k].w > cw;
        badH = badH || page->r[k].h > ch;
    }
    if (badW)
    {
        cw = MAX(cw, extW);
    }
    if (badH)
    {
        ch = MAX(ch, extH);
    }
    r = &page->r[i];
    if (r->x < 0 || r->y < 0 || r->w <= 0 || r->h <= 0 || r->x >= cw || r->y >= ch)
    {
        return FALSE;
    }
    *x = (int)((gint64)r->x * winW / cw);
    *y = (int)((gint64)r->y * winH / ch);
    *w = (int)((gint64)MIN(r->x + r->w, cw) * winW / cw) - *x;
    *h = (int)((gint64)MIN(r->y + r->h, ch) * winH / ch) - *y;
    return *w > 0 && *h > 0;
}

void GsubDecFeed(GsubDec *d,const guint8 *data, gsize size, gint64 ptsMs, GsubPageFunc func, void *user)
{
    if (!d || !data || !func) return;
    switch (d->codec)
    {
    case GSUB_CODEC_PGS:
        PgsFeed(&d->pgs, data, size, ptsMs, func, user);
        break;
    case GSUB_CODEC_DVB:
        DvbFeed(&d->dvb, data, size, ptsMs, func, user);
        break;
    case GSUB_CODEC_DVD:
        DvdFeed(&d->dvd, data, size, ptsMs, func, user);
        break;
    default:
        break;
    }
}
