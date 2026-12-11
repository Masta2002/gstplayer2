/*
 * Host test of the limits of the picture subtitles (gstplayer2/gsubdec.c):
 * the window rectangle of a page whose canvas is smaller than its
 * rectangles, one rectangle for an object / region listed several times on
 * a page, the DVB display definition gone after a reset. Only GLib:
 *   cc -I gstplayer2 gstplayer2/gsubdec.c .github/ci/test_gsub_scale.c \
 *      $(pkg-config --cflags --libs glib-2.0) -o test_gsub_scale && ./test_gsub_scale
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
    GsubPage last; /* without the pixels */
} Got;

static void OnPage(const GsubPage *page, void *user)
{
    Got *g = user;
    g->pages++;
    g->last = *page;
}

/* PGS: 1920x1080, object 1 (4x2) eight times in the composition */
static gsize MakePgs(guint8 *p)
{
    static const guint8 pds[] = { 0x14, 0x00, 7, 0x00, 0x00, 0x01, 235, 128, 128, 255 };
    static const guint8 ods[] = {
        0x15, 0x00, 25,
        0x00, 0x01, 0x00, 0xC0, 0x00, 0x00, 18, 0x00, 0x04, 0x00, 0x02,
        0x00, 0x84, 0x01, 0x00, 0x00,
        0x00, 0x02, 0x01, 0x01, 0x00, 0x00,
        0x00, 0x00, 0x00,
    };
    static const guint8 end[] = { 0x80, 0x00, 0x00 };
    static const guint8 pcs[] = { 0x07, 0x80, 0x04, 0x38, 0x10, 0x00, 0x01, 0x80, 0x00, 0x00, GSUB_MAX_RECTS };
    gsize n = 0;
    int i;
    p[n++] = 0x16;
    p[n++] = 0x00;
    p[n++] = (guint8)(sizeof(pcs) + 8 * GSUB_MAX_RECTS);
    memcpy(p + n, pcs, sizeof(pcs));
    n += sizeof(pcs);
    for (i = 0; i < GSUB_MAX_RECTS; ++i)
    {
        const guint8 comp[8] = { 0x00, 0x01, 0x00, 0x00, 0x00, (guint8)(10 * i), 0x03, 0x84 };
        memcpy(p + n, comp, 8);
        n += 8;
    }
    memcpy(p + n, pds, sizeof(pds));
    n += sizeof(pds);
    memcpy(p + n, ods, sizeof(ods));
    n += sizeof(ods);
    memcpy(p + n, end, sizeof(end));
    n += sizeof(end);
    return n;
}

/* DVB: a display definition of 1x1, then region 0 (8x2) three times on the page */
static const guint8 g_dvb_dds[] = {
    0x20, 0x00,
    0x0f, 0x14, 0x00, 0x01, 0x00, 5,                   /* display definition 1x1 */
    0x00, 0x00, 0x00, 0x00, 0x00,
    0x0f, 0x10, 0x00, 0x01, 0x00, 20,                  /* page composition, mode change */
    0x05, 0x08,
    0x00, 0x00, 0x00, 50, 0x01, 0xf4,
    0x00, 0x00, 0x00, 60, 0x01, 0xf4,
    0x00, 0x00, 0x00, 70, 0x01, 0xf4,
    0x0f, 0x11, 0x00, 0x01, 0x00, 22,                  /* region composition, object 1 twice */
    0x00, 0x00, 0x00, 0x08, 0x00, 0x02, 0x48, 0x00, 0x00, 0x00,
    0x00, 0x01, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x01, 0x00, 0x00, 0x00, 0x00,
    0x0f, 0x12, 0x00, 0x01, 0x00, 8,                   /* CLUT */
    0x00, 0x00, 0x01, 0x41, 235, 128, 128, 0,
    0x0f, 0x13, 0x00, 0x01, 0x00, 14,                  /* object data, top field only */
    0x00, 0x01, 0x00, 0x00, 7, 0x00, 0x00,
    0x11, 0x11, 0x11, 0x11, 0x11, 0x00, 0xf0,
    0x0f, 0x80, 0x00, 0x01, 0x00, 0,                   /* end of display set */
    0xff,
};

int main(void)
{
    GsubPage page;
    guint8 pgs[256];
    gsize pgsLen;
    Got got;
    GsubDec *d;
    int x = -1, y = -1, w = -1, h = -1;

    printf("window rectangle\n");
    memset(&page, 0, sizeof(page));
    page.canvasW = 1920;
    page.canvasH = 1080;
    page.n = 1;
    page.r[0].x = 100;
    page.r[0].y = 900;
    page.r[0].w = 4;
    page.r[0].h = 2;
    expect("valid: shown", GsubRectToWindow(&page, 0, 1280, 720, &x, &y, &w, &h), 1);
    expect("valid: x", x, 66);
    expect("valid: y", y, 600);
    expect("valid: w", w, 3);
    expect("valid: h", h, 1);
    /* canvas 1x1, a 1x1166 rectangle: was 1280x839520 */
    page.canvasW = 1;
    page.canvasH = 1;
    page.r[0].x = 0;
    page.r[0].y = 0;
    page.r[0].w = 1;
    page.r[0].h = 1166;
    expect("small canvas: shown", GsubRectToWindow(&page, 0, 1280, 720, &x, &y, &w, &h), 1);
    expect("small canvas: x", x, 0);
    expect("small canvas: y", y, 0);
    expect("small canvas: w", w, 1280);
    expect("small canvas: h", h, 720);
    /* SD DVB: 720x576, a region over the right edge (700 + 40) is clipped,
     * the canvas stays (the other region where it was) */
    page.canvasW = 720;
    page.canvasH = 576;
    page.n = 2;
    page.r[0].x = 700;
    page.r[0].y = 500;
    page.r[0].w = 40;
    page.r[0].h = 40;
    page.r[1].x = 100;
    page.r[1].y = 500;
    page.r[1].w = 200;
    page.r[1].h = 40;
    expect("overhang: shown", GsubRectToWindow(&page, 0, 1280, 720, &x, &y, &w, &h), 1);
    expect("overhang: x", x, 1244);
    expect("overhang: y", y, 625);
    expect("overhang: w (clipped)", w, 36);
    expect("overhang: h", h, 50);
    expect("overhang, other: shown", GsubRectToWindow(&page, 1, 1280, 720, &x, &y, &w, &h), 1);
    expect("overhang, other: x", x, 177);
    expect("overhang, other: y", y, 625);
    expect("overhang, other: w", w, 356);
    expect("overhang, other: h", h, 50);
    page.n = 1;
    /* no canvas: the window */
    page.canvasW = page.canvasH = 0;
    page.r[0].x = 640;
    page.r[0].y = 360;
    page.r[0].w = 640;
    page.r[0].h = 360;
    expect("no canvas: shown", GsubRectToWindow(&page, 0, 1280, 720, &x, &y, &w, &h), 1);
    expect("no canvas: x + w", x + w, 1280);
    expect("no canvas: y + h", y + h, 720);
    page.r[0].w = 0;
    expect("empty: not shown", GsubRectToWindow(&page, 0, 1280, 720, &x, &y, &w, &h), 0);
    expect("index out of the page", GsubRectToWindow(&page, 1, 1280, 720, &x, &y, &w, &h), 0);

    printf("PGS: one object eight times\n");
    memset(&got, 0, sizeof(got));
    pgsLen = MakePgs(pgs);
    d = GsubDecNew(GSUB_CODEC_PGS);
    GsubDecFeed(d, pgs, pgsLen, 5000, OnPage, &got);
    expect("pages", got.pages, 1);
    expect("rects", got.last.n, 1);
    expect("x", got.last.r[0].x, 0);
    GsubDecFree(d);

    printf("DVB: one region three times, display definition after a reset\n");
    memset(&got, 0, sizeof(got));
    d = GsubDecNew(GSUB_CODEC_DVB);
    GsubDecFeed(d, g_dvb_dds, sizeof(g_dvb_dds), 1000, OnPage, &got);
    expect("pages", got.pages, 1);
    expect("canvas w (display definition)", got.last.canvasW, 1);
    expect("rects", got.last.n, 1);
    expect("x", got.last.r[0].x, 50);
    expect("w", got.last.r[0].w, 8);
    GsubDecReset(d);
    /* the same without the display definition */
    GsubDecFeed(d, g_dvb_dds + 13, sizeof(g_dvb_dds) - 13, 2000, OnPage, &got);
    expect("pages", got.pages, 2);
    expect("canvas w after the reset", got.last.canvasW, 720);
    expect("canvas h after the reset", got.last.canvasH, 576);
    GsubDecFree(d);

    printf(g_failed ? "FAILED\n" : "all ok\n");
    return g_failed;
}
