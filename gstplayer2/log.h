/* the log of the player and the log aids for bug reports: see log.c */
#ifndef GSTPLAYER2_LOG_H
#define GSTPLAYER2_LOG_H

#include <glib.h>

/* the front end's stderr: 2, or the saved one while the log copies stderr
 * (async-signal-safe writes go here so nothing is lost on _exit) */
extern int g_log_err_fd;

/* the first thing of main(): stderr also into the last lines, the crash
 * handlers, the last lines written at exit */
void LogInit(void);
/* the log file (NULL: none) and the GStreamer debug level 0..9 (-1: keep
 * GST_DEBUG); before gst_init, before the first message */
void LogStart(const char *path, int level);
/* -L KEY:VALUE as exteplayer3 (LOG_TIME:0|1|2); FALSE: no KEY:VALUE */
gboolean LogOption(const char *opt);
gboolean LogTimeOn(void);
/* after gst_init: GStreamer's debug output into the log file, its
 * warnings and errors into the last lines */
void LogGst(void);

/* a line in the last lines (the time is put in front) */
void LogRingAdd(const char *fmt, ...) G_GNUC_PRINTF(1, 2);
/* the last lines into the file, async-signal-safe (no lock) */
void LogRingWrite(const char *head);
/* with --log: the lines still in the stderr pipe to the front end, before a
 * signal handler's last line and _exit (async-signal-safe) */
void LogDrainPipe(void);
/* a diagnostic line: in the last lines, printed on stdout with LOG_TIME */
void LogDiag(const char *fmt, ...) G_GNUC_PRINTF(1, 2);

#endif
