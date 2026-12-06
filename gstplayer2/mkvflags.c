/*
 * The forced flag of the Matroska subtitle tracks (FlagForced, 0x55AA):
 * matroskademux keeps it to itself, exteplayer3 reports it as "f":1 and
 * E2iPlayer switches such a track on by itself. Read from the Tracks
 * element at the start of a local file.
 */
#include <stdio.h>
#include <string.h>

#include "mkvflags.h"

#define MKV_ID_EBML 0x1A45DFA3u
#define MKV_ID_SEGMENT 0x18538067u
#define MKV_ID_TRACKS 0x1654AE6Bu
#define MKV_ID_CLUSTER 0x1F43B675u
#define MKV_ID_TRACKENTRY 0xAEu
#define MKV_ID_TRACKTYPE 0x83u
#define MKV_ID_FLAGFORCED 0x55AAu
#define MKV_TRACK_SUBTITLE 0x11u
#define MKV_SIZE_UNKNOWN ((guint64)-1)

/* an element ID (1..4 bytes, marker kept); 0 = none */
static gsize MkvId(const guint8 *p, gsize len, guint32 *id)
{
    gsize n = 1;
    guint8 mask = 0x80;
    gsize i;
    if (!len)
    {
        return 0;
    }
    while (n <= 4 && !(p[0] & mask))
    {
        mask >>= 1;
        ++n;
    }
    if (n > 4 || n > len)
    {
        return 0;
    }
    *id = 0;
    for (i = 0; i < n; ++i)
    {
        *id = (*id << 8) | p[i];
    }
    return n;
}

/* an element size (1..8 bytes, marker removed; all ones = unknown) */
static gsize MkvSize(const guint8 *p, gsize len, guint64 *size)
{
    gsize n = 1;
    guint8 mask = 0x80;
    gsize i;
    gboolean ones;
    if (!len)
    {
        return 0;
    }
    while (n <= 8 && !(p[0] & mask))
    {
        mask >>= 1;
        ++n;
    }
    if (n > 8 || n > len)
    {
        return 0;
    }
    *size = p[0] & (guint8)(mask - 1);
    ones = (*size == (guint64)(mask - 1));
    for (i = 1; i < n; ++i)
    {
        *size = (*size << 8) | p[i];
        ones = ones && (0xFF == p[i]);
    }
    if (ones)
    {
        *size = MKV_SIZE_UNKNOWN;
    }
    return n;
}

static guint64 MkvUint(const guint8 *p, guint64 len)
{
    guint64 v = 0;
    guint64 i;
    for (i = 0; i < len && i < 8; ++i)
    {
        v = (v << 8) | p[i];
    }
    return v;
}

/* one TrackEntry: subtitle? forced? */
static void MkvTrackEntry(const guint8 *p, gsize len, gboolean *subtitle, gboolean *forced)
{
    gsize pos = 0;
    *subtitle = FALSE;
    *forced = FALSE;
    while (pos < len)
    {
        guint32 id = 0;
        guint64 size = 0;
        gsize a = MkvId(p + pos, len - pos, &id);
        gsize b = a ? MkvSize(p + pos + a, len - pos - a, &size) : 0;
        if (!a || !b || MKV_SIZE_UNKNOWN == size || size > len - pos - a - b)
        {
            return;
        }
        pos += a + b;
        if (MKV_ID_TRACKTYPE == id)
        {
            *subtitle = (MKV_TRACK_SUBTITLE == MkvUint(p + pos, size));
        }
        else if (MKV_ID_FLAGFORCED == id)
        {
            *forced = (0 != MkvUint(p + pos, size));
        }
        pos += (gsize)size;
    }
}

int MkvSubtitleForced(const guint8 *buf, gsize len, guint8 *forced, int max)
{
    gsize pos = 0;
    gsize end = len;
    int n = 0;
    gboolean inSegment = FALSE;

    while (pos < end)
    {
        guint32 id = 0;
        guint64 size = 0;
        gsize a = MkvId(buf + pos, end - pos, &id);
        gsize b = a ? MkvSize(buf + pos + a, end - pos - a, &size) : 0;
        if (!a || !b)
        {
            return -1;
        }
        pos += a + b;
        if (MKV_ID_SEGMENT == id && !inSegment)
        {
            /* its children follow; an unknown size runs to the end */
            inSegment = TRUE;
            if (MKV_SIZE_UNKNOWN != size && size < end - pos)
            {
                end = pos + (gsize)size;
            }
            continue;
        }
        if (MKV_ID_CLUSTER == id)
        {
            return -1; /* the media before any Tracks */
        }
        if (MKV_SIZE_UNKNOWN == size || size > end - pos)
        {
            return -1; /* Tracks beyond what was read */
        }
        if (MKV_ID_TRACKS == id)
        {
            gsize tp = pos;
            gsize tend = pos + (gsize)size;
            while (tp < tend)
            {
                guint32 tid = 0;
                guint64 tsize = 0;
                gsize ta = MkvId(buf + tp, tend - tp, &tid);
                gsize tb = ta ? MkvSize(buf + tp + ta, tend - tp - ta, &tsize) : 0;
                if (!ta || !tb || MKV_SIZE_UNKNOWN == tsize || tsize > tend - tp - ta - tb)
                {
                    break;
                }
                tp += ta + tb;
                if (MKV_ID_TRACKENTRY == tid)
                {
                    gboolean sub = FALSE;
                    gboolean frc = FALSE;
                    MkvTrackEntry(buf + tp, (gsize)tsize, &sub, &frc);
                    if (sub && n < max)
                    {
                        forced[n++] = frc ? 1 : 0;
                    }
                }
                tp += (gsize)tsize;
            }
            return n;
        }
        pos += (gsize)size; /* EBML header, SeekHead, Info, ... */
    }
    return -1;
}

int MkvSubtitleForcedFile(const char *path, guint8 *forced, int max)
{
    /* Tracks comes right after the SeekHead / Info: the first 4 MB */
    const gsize want = 4 * 1024 * 1024;
    guint8 *buf;
    gsize got;
    int n;
    FILE *f = fopen(path, "rb");
    if (!f)
    {
        return -1;
    }
    buf = g_malloc(want);
    got = fread(buf, 1, want, f);
    fclose(f);
    n = MkvSubtitleForced(buf, got, forced, max);
    g_free(buf);
    return n;
}
