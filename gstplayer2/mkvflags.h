#ifndef MKVFLAGS_H
#define MKVFLAGS_H

#include <glib.h>

/* the forced flags (0 / 1) of the subtitle tracks in file order, from a
 * buffer with the start of a Matroska file; the number of subtitle tracks,
 * -1 when no Tracks element is in the buffer */
int MkvSubtitleForced(const guint8 *buf, gsize len, guint8 *forced, int max);
/* the same from the first 4 MB of a file */
int MkvSubtitleForcedFile(const char *path, guint8 *forced, int max);

#endif
