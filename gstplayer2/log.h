/* optional log file of the player: see log.c */
#ifndef GSTPLAYER2_LOG_H
#define GSTPLAYER2_LOG_H

/* the front end's stderr: 2, or the saved one while the log copies stderr
 * (async-signal-safe writes go here so nothing is lost on _exit) */
extern int g_log_err_fd;

/* the log file (NULL: none) and the GStreamer debug level 0..9 (-1: keep
 * GST_DEBUG); before gst_init, before the first message */
void LogStart(const char *path, int level);
/* after gst_init: GStreamer's debug output into the log file */
void LogGst(void);

#endif
