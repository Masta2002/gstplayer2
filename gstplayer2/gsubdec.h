#ifndef GSUBDEC_H
#define GSUBDEC_H

#include <glib.h>

/*
 * Picture subtitles (Blu-ray PGS, DVB, DVD sub-pictures) decoded to RGBA
 * rectangles on the canvas of the stream - no GStreamer, no FFmpeg (the CI
 * tests it on the host). gsub.c scales them to the window of the front end
 * and writes them as PNG files, as exteplayer3 -G.
 */

#define GSUB_MAX_RECTS 8

typedef enum
{
    GSUB_CODEC_NONE = 0,
    GSUB_CODEC_PGS,
    GSUB_CODEC_DVB,
    GSUB_CODEC_DVD
} GsubCodec;

typedef struct
{
    int x, y, w, h;   /* on the canvas */
    guint8 *rgba;     /* w * h * 4, straight (not premultiplied) alpha */
} GsubRect;

/* one page: replaces the page before it; n == 0 clears the screen */
typedef struct
{
    int canvasW, canvasH;
    gint64 startMs;   /* stream time */
    gint64 endMs;     /* -1: until the next page */
    int n;
    GsubRect r[GSUB_MAX_RECTS];
} GsubPage;

typedef struct GsubDec GsubDec;
typedef void (*GsubPageFunc)(const GsubPage *page, void *user);

GsubDec *GsubDecNew(GsubCodec codec);
void GsubDecFree(GsubDec *d);
GsubCodec GsubDecCodec(const GsubDec *d);
/* after a seek: partial data and the state of the stream go */
void GsubDecReset(GsubDec *d);
/* DVD: the 16 colours of the stream (0x00YYCrCb, Matroska idx / IFO) */
void GsubDecSetClut(GsubDec *d, const guint32 clut[16]);
/* DVD: the size of the picture the coordinates refer to (720 x 576 default) */
void GsubDecSetCanvas(GsubDec *d, int w, int h);
/* one buffer of the demuxer with its stream time; complete pages go to
 * func (their rectangles are valid only during the call) */
void GsubDecFeed(GsubDec *d, const guint8 *data, gsize size, gint64 ptsMs, GsubPageFunc func, void *user);

/* rectangle i of a page on a window of winW x winH: the canvas taken at
 * least as large as the rectangles of the page, the result clipped to the
 * window; FALSE: nothing to show */
gboolean GsubRectToWindow(const GsubPage *page, int i, int winW, int winH, int *x, int *y, int *w, int *h);

/* limited range YCbCr to RGB, BT.709 or BT.601 (exported for the test) */
void GsubYuvToRgb(int y, int cb, int cr, gboolean bt709, guint8 rgb[3]);

#endif
