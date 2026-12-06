/*
 * Host test of the picture subtitle decoders (gstplayer2/gsubdec.c): one
 * hand-made PGS display set, DVB display set and DVD SPU packet each, with
 * the rectangle and its colours they must give. Only GLib:
 *   cc -I gstplayer2 gstplayer2/gsubdec.c .github/ci/test_gsubdec.c \
 *      $(pkg-config --cflags --libs glib-2.0) -o test_gsubdec && ./test_gsubdec
 */
#include <stdio.h>
#include <string.h>
#include "gsubdec.h"

static int g_failed = 0;

static void expect(const char *name, long long got, long long want)
{
    printf("  [%s] %s: %lld\n", got == want ? "ok" : "FAIL", name, got);
    if (got != want)
    {
        printf("         expected %lld\n", want);
        g_failed = 1;
    }
}

typedef struct
{
    int pages;
    GsubPage last;     /* without the pixels */
    guint8 px0[4];     /* the first pixel of the first rectangle */
    guint8 pxLast[4];  /* its last pixel */
    guint8 px01[4];    /* x 0, y 1 */
} Got;

static void OnPage(const GsubPage *page, void *user)
{
    Got *g = user;
    g->pages++;
    g->last = *page;
    memset(g->px0, 0xee, 4);
    memset(g->pxLast, 0xee, 4);
    memset(g->px01, 0xee, 4);
    if (page->n > 0)
    {
        const GsubRect *r = &page->r[0];
        memcpy(g->px0, r->rgba, 4);
        memcpy(g->pxLast, r->rgba + ((gsize)r->w * r->h - 1) * 4, 4);
        if (r->h > 1)
        {
            memcpy(g->px01, r->rgba + (gsize)r->w * 4, 4);
        }
    }
}

/* PGS: 1920x1080, object 1 (4x2) at 100,900; line 1 four pixels of colour 1,
 * line 2 two transparent and two of colour 1. Palette 0: 1 = white */
static const guint8 g_pgs[] = {
    0x16, 0x00, 19,                                    /* PCS */
    0x07, 0x80, 0x04, 0x38, 0x10, 0x00, 0x01, 0x80, 0x00, 0x00, 0x01,
    0x00, 0x01, 0x00, 0x00, 0x00, 100, 0x03, 0x84,
    0x14, 0x00, 7,                                     /* PDS */
    0x00, 0x00, 0x01, 235, 128, 128, 255,
    0x15, 0x00, 25,                                    /* ODS, 14 bytes RLE */
    0x00, 0x01, 0x00, 0xC0, 0x00, 0x00, 18, 0x00, 0x04, 0x00, 0x02,
    0x00, 0x84, 0x01, 0x00, 0x00,                      /* 4 x colour 1, end of line */
    0x00, 0x02, 0x01, 0x01, 0x00, 0x00,                /* 2 x 0, 1, 1, end of line */
    0x00, 0x00, 0x00,                                  /* (padding in the RLE) */
    0x80, 0x00, 0x00,                                  /* END */
};

/* PGS: a display set without objects clears the screen */
static const guint8 g_pgs_clear[] = {
    0x16, 0x00, 11,
    0x07, 0x80, 0x04, 0x38, 0x10, 0x00, 0x02, 0x00, 0x00, 0x00, 0x00,
    0x80, 0x00, 0x00,
};

/* DVB: region 0 (8x2, 4 bit, CLUT 0) at 50,500 with object 1 at 0,0;
 * CLUT 0 entry 1 = white; the object: 8 pixels of 1 per field line */
static const guint8 g_dvb[] = {
    0x20, 0x00,
    0x0f, 0x10, 0x00, 0x01, 0x00, 8,                   /* page composition, mode change */
    0x05, 0x08, 0x00, 0x00, 0x00, 50, 0x01, 0xf4,
    0x0f, 0x11, 0x00, 0x01, 0x00, 16,                  /* region composition */
    0x00, 0x00, 0x00, 0x08, 0x00, 0x02, 0x48, 0x00, 0x00, 0x00,
    0x00, 0x01, 0x00, 0x00, 0x00, 0x00,
    0x0f, 0x12, 0x00, 0x01, 0x00, 8,                   /* CLUT */
    0x00, 0x00, 0x01, 0x41, 235, 128, 128, 0,
    0x0f, 0x13, 0x00, 0x01, 0x00, 14,                  /* object data, top field only */
    0x00, 0x01, 0x00, 0x00, 7, 0x00, 0x00,
    0x11, 0x11, 0x11, 0x11, 0x11, 0x00, 0xf0,
    0x0f, 0x80, 0x00, 0x01, 0x00, 0,                   /* end of display set */
    0xff,
};

/* DVD: 4x2 at 10,20, colour slot 1 = CLUT entry 1 (white), alpha 15;
 * start at 0, stop at date 100 (1137 ms) */
static const guint8 g_dvd[] = {
    0x00, 36, 0x00, 6,
    0x11, 0x11,                                        /* the two fields */
    0x00, 0x00, 0x00, 30,                              /* sequence 1 */
    0x03, 0x00, 0x10,
    0x04, 0x00, 0xF0,
    0x05, 0x00, 0xA0, 0x0D, 0x01, 0x40, 0x15,
    0x06, 0x00, 0x04, 0x00, 0x05,
    0x01, 0xFF,
    0x00, 100, 0x00, 30,                               /* sequence 2: stop */
    0x02, 0xFF,
};

int main(void)
{
    guint8 rgb[3];
    Got got;
    GsubDec *d;
    guint32 clut[16] = { 0 };

    printf("YCbCr\n");
    GsubYuvToRgb(235, 128, 128, TRUE, rgb);
    expect("white r", rgb[0], 255);
    GsubYuvToRgb(16, 128, 128, FALSE, rgb);
    expect("black g", rgb[1], 0);

    printf("PGS\n");
    memset(&got, 0, sizeof(got));
    d = GsubDecNew(GSUB_CODEC_PGS);
    GsubDecFeed(d, g_pgs, sizeof(g_pgs), 5000, OnPage, &got);
    expect("pages", got.pages, 1);
    expect("canvas w", got.last.canvasW, 1920);
    expect("canvas h", got.last.canvasH, 1080);
    expect("start", got.last.startMs, 5000);
    expect("end unknown", got.last.endMs, -1);
    expect("rects", got.last.n, 1);
    expect("x", got.last.r[0].x, 100);
    expect("y", got.last.r[0].y, 900);
    expect("w", got.last.r[0].w, 4);
    expect("h", got.last.r[0].h, 2);
    expect("pixel 0 alpha", got.px0[3], 255);
    expect("pixel 0 red", got.px0[0], 255);
    expect("pixel 0,1 transparent", got.px01[3], 0);
    expect("last pixel alpha", got.pxLast[3], 255);
    GsubDecFeed(d, g_pgs_clear, sizeof(g_pgs_clear), 7000, OnPage, &got);
    expect("clear: pages", got.pages, 2);
    expect("clear: rects", got.last.n, 0);
    expect("clear: start", got.last.startMs, 7000);
    GsubDecFree(d);

    printf("DVB\n");
    memset(&got, 0, sizeof(got));
    d = GsubDecNew(GSUB_CODEC_DVB);
    GsubDecFeed(d, g_dvb, sizeof(g_dvb), 1000, OnPage, &got);
    expect("pages", got.pages, 1);
    expect("canvas w", got.last.canvasW, 720);
    expect("canvas h", got.last.canvasH, 576);
    expect("rects", got.last.n, 1);
    expect("x", got.last.r[0].x, 50);
    expect("y", got.last.r[0].y, 500);
    expect("w", got.last.r[0].w, 8);
    expect("h", got.last.r[0].h, 2);
    expect("pixel 0 alpha", got.px0[3], 255);
    expect("pixel 0 green", got.px0[1], 255);
    expect("last pixel alpha (bottom field)", got.pxLast[3], 255);
    GsubDecFree(d);

    printf("DVD\n");
    memset(&got, 0, sizeof(got));
    d = GsubDecNew(GSUB_CODEC_DVD);
    clut[1] = 0x00EB8080;
    GsubDecSetClut(d, clut);
    /* in two parts, as PES of a program stream */
    GsubDecFeed(d, g_dvd, 10, 2000, OnPage, &got);
    expect("no page from the first part", got.pages, 0);
    GsubDecFeed(d, g_dvd + 10, sizeof(g_dvd) - 10, -1, OnPage, &got);
    expect("pages", got.pages, 1);
    expect("canvas w", got.last.canvasW, 720);
    expect("canvas h", got.last.canvasH, 576);
    expect("start", got.last.startMs, 2000);
    expect("end", got.last.endMs, 2000 + (100 << 10) / 90);
    expect("rects", got.last.n, 1);
    expect("x", got.last.r[0].x, 10);
    expect("y", got.last.r[0].y, 20);
    expect("w", got.last.r[0].w, 4);
    expect("h", got.last.r[0].h, 2);
    expect("pixel 0 alpha", got.px0[3], 255);
    expect("pixel 0 blue", got.px0[2], 255);
    expect("last pixel alpha", got.pxLast[3], 255);
    GsubDecReset(d);
    GsubDecFree(d);

    printf(g_failed ? "FAILED\n" : "all ok\n");
    return g_failed;
}
