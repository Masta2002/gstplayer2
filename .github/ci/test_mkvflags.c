/*
 * Host test of the Matroska forced flags (gstplayer2/mkvflags.c). Only GLib:
 *   cc -I gstplayer2 gstplayer2/mkvflags.c .github/ci/test_mkvflags.c \
 *      $(pkg-config --cflags --libs glib-2.0) -o test_mkvflags && ./test_mkvflags
 */
#include <stdio.h>
#include <string.h>
#include "mkvflags.h"

static int g_failed = 0;

static void expect(const char *name, int got, int want)
{
    printf("  [%s] %s: %d%s\n", got == want ? "ok" : "FAIL", name, got, got == want ? "" : " (expected other)");
    if (got != want)
    {
        printf("         expected %d\n", want);
        g_failed = 1;
    }
}

/* video, SRT, forced SRT, audio - as sub_multi.mkv */
static const guint8 g_file[] = {
    0x1A, 0x45, 0xDF, 0xA3, 0x84, 0x42, 0x86, 0x81, 0x01,              /* EBML, EBMLVersion 1 */
    0x18, 0x53, 0x80, 0x67, 0x01, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, /* Segment, unknown size */
    0x15, 0x49, 0xA9, 0x66, 0x83, 0x2A, 0xD7, 0xB1,                    /* Info (3 bytes) */
    0x16, 0x54, 0xAE, 0x6B, 0x80 | 36,                                 /* Tracks, 36 bytes */
    0xAE, 0x86, 0xD7, 0x81, 0x01, 0x83, 0x81, 0x01,                    /* video */
    0xAE, 0x86, 0xD7, 0x81, 0x02, 0x83, 0x81, 0x11,                    /* SRT */
    0xAE, 0x8A, 0xD7, 0x81, 0x03, 0x83, 0x81, 0x11, 0x55, 0xAA, 0x81, 0x01, /* forced SRT */
    0xAE, 0x86, 0xD7, 0x81, 0x04, 0x83, 0x81, 0x02,                    /* audio */
    0x1F, 0x43, 0xB6, 0x75, 0x80,                                      /* Cluster (empty) */
};

int main(void)
{
    guint8 forced[8] = { 9, 9, 9, 9, 9, 9, 9, 9 };
    int n;
    printf("Matroska forced flags\n");
    n = MkvSubtitleForced(g_file, sizeof(g_file), forced, 8);
    expect("subtitle tracks", n, 2);
    expect("SRT: not forced", forced[0], 0);
    expect("second SRT: forced", forced[1], 1);
    n = MkvSubtitleForced(g_file, 30, forced, 8);
    expect("Tracks cut off: none", n, -1);
    {
        /* a Cluster before any Tracks */
        static const guint8 cl[] = { 0x18, 0x53, 0x80, 0x67, 0x88, 0x1F, 0x43, 0xB6, 0x75, 0x80, 0, 0, 0 };
        expect("Cluster first: none", MkvSubtitleForced(cl, sizeof(cl), forced, 8), -1);
    }
    n = MkvSubtitleForced(g_file, sizeof(g_file), forced, 1);
    expect("at most max", n, 1);
    expect("not an MKV: none", MkvSubtitleForced((const guint8 *)"\0\0\0\x18" "ftypisom", 12, forced, 8), -1);
    return g_failed;
}
