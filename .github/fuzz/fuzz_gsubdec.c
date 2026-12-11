/*
 * libFuzzer harness: the picture subtitle decoders (gstplayer2/gsubdec.c).
 * Input:  [codec] [flags] [clut 64 bytes if flags & 1] then records
 *         [len hi] [len lo] [op] [len bytes] - one GsubDecFeed each
 *         (op & 1: GsubDecReset first, op & 2: pts -1).
 * codec % 3: PGS / DVB / DVD; flags & 2: DVD canvas 720x480 (as gsub.c).
 */
#include <stdint.h>
#include <stddef.h>
#include <string.h>
#include "gsubdec.h"

static volatile unsigned g_sink;

static void OnPage(const GsubPage *page, void *user)
{
    unsigned acc = 0;
    int i;
    (void)user;
    for (i = 0; i < page->n && i < GSUB_MAX_RECTS; ++i)
    {
        const GsubRect *r = &page->r[i];
        size_t k, n;
        if (r->w <= 0 || r->h <= 0 || !r->rgba)
        {
            continue;
        }
        n = (size_t)r->w * (size_t)r->h * 4;
        for (k = 0; k < n; ++k)
        {
            acc += r->rgba[k]; /* every pixel the front end would read */
        }
    }
    g_sink += acc;
}

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size)
{
    static const GsubCodec codecs[3] = { GSUB_CODEC_PGS, GSUB_CODEC_DVB, GSUB_CODEC_DVD };
    GsubDec *d;
    size_t pos = 2;
    gint64 pts = 1000;
    if (size < 2)
    {
        return 0;
    }
    d = GsubDecNew(codecs[data[0] % 3]);
    if (!d)
    {
        return 0;
    }
    if (data[1] & 2)
    {
        GsubDecSetCanvas(d, 720, 480);
    }
    if ((data[1] & 1) && size - pos >= 64)
    {
        guint32 clut[16];
        int i;
        for (i = 0; i < 16; ++i)
        {
            const uint8_t *c = data + pos + i * 4;
            clut[i] = (guint32)c[0] << 24 | (guint32)c[1] << 16 | (guint32)c[2] << 8 | c[3];
        }
        GsubDecSetClut(d, clut);
        pos += 64;
    }
    while (pos + 3 <= size)
    {
        size_t len = ((size_t)data[pos] << 8) | data[pos + 1];
        uint8_t op = data[pos + 2];
        uint8_t *copy;
        pos += 3;
        if (len > size - pos)
        {
            len = size - pos;
        }
        if (op & 1)
        {
            GsubDecReset(d);
        }
        /* an exact-size copy: reads past the buffer are caught */
        copy = g_malloc(len ? len : 1);
        memcpy(copy, data + pos, len);
        GsubDecFeed(d, copy, len, (op & 2) ? -1 : pts, OnPage, NULL);
        g_free(copy);
        pos += len;
        pts += 40;
    }
    GsubDecFree(d);
    return 0;
}
