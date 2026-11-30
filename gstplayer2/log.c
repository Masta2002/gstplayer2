/*
 * Optional log file (--log <file>, GSTPLAYER2_LOG=<file>, -L <level> as
 * exteplayer3): every JSON line the player sends the front end, with the
 * time, and GStreamer's debug output (level 2 = warnings by default) go to
 * one file - for a problem on a receiver one file says it all. Without a
 * log nothing changes: stderr stays the front end's alone.
 *
 * stderr is copied by a thread: fd 2 becomes a pipe, the thread writes each
 * chunk to the front end's stderr (saved, g_log_err_fd) and the file. At
 * exit the pipe is closed and drained, so the last lines (PLAYBACK_STOP)
 * still reach the front end.
 */
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include <gst/gst.h>

#include "log.h"

int g_log_err_fd = 2;

static FILE *g_log_file = NULL;
static GMutex g_log_lock;
static GThread *g_log_thread = NULL;
static int g_log_pipe = -1;          /* read end */
static int g_log_level = -1;

static void LogStamp(char *buf, size_t size)
{
    gint64 us = g_get_real_time();
    time_t sec = (time_t)(us / G_USEC_PER_SEC);
    struct tm tmv;
    localtime_r(&sec, &tmv);
    snprintf(buf, size, "%02d:%02d:%02d.%03d", tmv.tm_hour, tmv.tm_min, tmv.tm_sec,
             (int)((us / 1000) % 1000));
}

/* the player's stderr, line by line into the file */
static gpointer LogCopy(G_GNUC_UNUSED gpointer data)
{
    char buf[4096];
    GString *line = g_string_new(NULL);
    for (;;)
    {
        ssize_t n = read(g_log_pipe, buf, sizeof(buf));
        ssize_t i;
        if (n < 0 && EINTR == errno)
        {
            continue;
        }
        if (n <= 0)
        {
            break;
        }
        {
            ssize_t off = 0;
            while (off < n)
            {
                ssize_t w = write(g_log_err_fd, buf + off, (size_t)(n - off));
                if (w <= 0)
                {
                    break;
                }
                off += w;
            }
        }
        for (i = 0; i < n; ++i)
        {
            if ('\n' == buf[i])
            {
                char stamp[16];
                LogStamp(stamp, sizeof(stamp));
                g_mutex_lock(&g_log_lock);
                fprintf(g_log_file, "%s %s\n", stamp, line->str);
                fflush(g_log_file);
                g_mutex_unlock(&g_log_lock);
                g_string_truncate(line, 0);
            }
            else
            {
                g_string_append_c(line, buf[i]);
            }
        }
    }
    g_string_free(line, TRUE);
    return NULL;
}

/* exit(): stderr back to the front end, the rest of the pipe copied */
static void LogStop(void)
{
    if (!g_log_thread)
    {
        return;
    }
    fflush(stderr);
    dup2(g_log_err_fd, STDERR_FILENO); /* the pipe's last writer goes: EOF */
    g_thread_join(g_log_thread);
    g_log_thread = NULL;
    close(g_log_pipe);
    /* GStreamer threads may still log at exit (a pipeline that did not
     * stop): the file closed under the lock LogGstLine writes under */
    g_mutex_lock(&g_log_lock);
    if (g_log_file)
    {
        fclose(g_log_file);
        g_log_file = NULL;
    }
    g_mutex_unlock(&g_log_lock);
}

void LogStart(const char *path, int level)
{
    int p[2];
    char stamp[16];
    if (level >= 0)
    {
        g_log_level = level;
    }
    if (!path || !*path || g_log_file)
    {
        return;
    }
    g_log_file = fopen(path, "a");
    if (!g_log_file)
    {
        return;
    }
    if (g_log_level < 0)
    {
        g_log_level = 2; /* warnings */
    }
    LogStamp(stamp, sizeof(stamp));
    fprintf(g_log_file, "%s ---- gstplayer2 log, GStreamer debug level %d\n", stamp, g_log_level);
    fflush(g_log_file);
    if (pipe(p) < 0)
    {
        return; /* the file still gets GStreamer's log */
    }
    fflush(stderr);
    g_log_err_fd = dup(STDERR_FILENO);
    if (g_log_err_fd < 0)
    {
        g_log_err_fd = 2;
        close(p[0]);
        close(p[1]);
        return;
    }
    dup2(p[1], STDERR_FILENO);
    close(p[1]);
    g_log_pipe = p[0];
    g_log_thread = g_thread_new("gst2-log", LogCopy, NULL);
    atexit(LogStop);
}

static void LogGstLine(GstDebugCategory *category, GstDebugLevel level, const gchar *file, const gchar *function,
                       gint line, GObject *object, GstDebugMessage *message, G_GNUC_UNUSED gpointer data)
{
    char stamp[16];
    const gchar *text = gst_debug_message_get(message);
    /* the name without the object lock: GStreamer logs while it holds that
     * lock (gst_pad_add_probe), gst_object_get_name() then waited for good;
     * GStreamer's own log function reads it the same way */
    const gchar *obj = (object && GST_IS_OBJECT(object)) ? GST_OBJECT_NAME(object) : NULL;
    if (level > gst_debug_category_get_threshold(category))
    {
        return;
    }
    LogStamp(stamp, sizeof(stamp));
    g_mutex_lock(&g_log_lock);
    if (g_log_file)
    {
        fprintf(g_log_file, "%s %-7s %-16s %s:%d:%s:<%s> %s\n", stamp, gst_debug_level_get_name(level),
                gst_debug_category_get_name(category), file, line, function, obj ? obj : "", text ? text : "");
        fflush(g_log_file);
    }
    g_mutex_unlock(&g_log_lock);
}

void LogGst(void)
{
    if (g_log_level >= 0 && (!g_getenv("GST_DEBUG") || !*g_getenv("GST_DEBUG")))
    {
        gst_debug_set_active(g_log_level > 0);
        gst_debug_set_default_threshold((GstDebugLevel)MIN(g_log_level, GST_LEVEL_MEMDUMP));
    }
    if (g_log_file)
    {
        /* into the file, not on the front end's stderr */
        gst_debug_remove_log_function(gst_debug_log_default);
        gst_debug_add_log_function(LogGstLine, NULL, NULL);
    }
}
