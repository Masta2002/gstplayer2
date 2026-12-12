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
 *
 * Log aids for bug reports, as exteplayer3 (-L LOG_TIME, "Logs for bug
 * reports" in its README):
 * - -L LOG_TIME:1 starts the printed debug lines (GStreamer's with -L
 *   <level>, the start summary, the status lines) with the local time,
 *   -L LOG_TIME:2 with the seconds since the start of the system as the
 *   kernel log (dmesg) writes them;
 * - the last 200 lines - the messages to the front end (not the J / BR
 *   answers), GStreamer's warnings and errors, the start summary and the
 *   status lines - go to /var/run/gstplayer2_last.log (mode 0600, no
 *   symlink followed; GSTPLAYER2_LAST_LOG=<file> elsewhere) at the end of
 *   the process and on a crash signal;
 * - an HTTP error of GStreamer (a segment, a key) as one
 *   {"log":"gst: ..."} line on stdout, also without any debug level.
 */
#define _GNU_SOURCE /* fopencookie */
#include <errno.h>
#include <execinfo.h>
#include <fcntl.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <ucontext.h>
#include <unistd.h>

#include <gst/gst.h>

#include "log.h"

int g_log_err_fd = 2;

static FILE *g_log_file = NULL;
static volatile int g_log_file_fd = -1; /* its fd, for LogDrainPipe (signal handlers) */
static GMutex g_log_lock;
static GThread *g_log_thread = NULL;
static int g_log_pipe = -1;          /* read end */
static int g_log_level = -1;
static int g_log_time = 0;           /* -L LOG_TIME: 0 none, 1 time of day, 2 kernel clock */
static gboolean g_gst_print = FALSE; /* LogGstLine prints up to g_log_level */

/* the time of a line: the time of day, or with LOG_TIME:2 the seconds since
 * the start of the system ("[ 1234.567890]", as dmesg) */
static void LogStamp(char *buf, size_t size)
{
    if (2 == g_log_time)
    {
        struct timespec up;
        clock_gettime(CLOCK_MONOTONIC, &up);
        snprintf(buf, size, "[%5ld.%06ld]", (long)up.tv_sec, (long)(up.tv_nsec / 1000));
        return;
    }
    gint64 us = g_get_real_time();
    time_t sec = (time_t)(us / G_USEC_PER_SEC);
    struct tm tmv;
    localtime_r(&sec, &tmv);
    snprintf(buf, size, "%02d:%02d:%02d.%03d", tmv.tm_hour, tmv.tm_min, tmv.tm_sec,
             (int)((us / 1000) % 1000));
}

/* ---- the last lines ---- */

#define LOG_RING_LINES 200
#define LOG_RING_WIDTH 256
static char g_ring[LOG_RING_LINES][LOG_RING_WIDTH];
static volatile unsigned int g_ring_count = 0; /* lines added in all */
static GMutex g_ring_lock;
static char g_ring_path[256] = "/var/run/gstplayer2_last.log";

static void LogRingAddV(const char *fmt, va_list vl)
{
    char line[LOG_RING_WIDTH];
    struct timespec up;
    int len;
    size_t n;

    clock_gettime(CLOCK_MONOTONIC, &up);
    len = snprintf(line, sizeof(line), "[%5ld.%03ld] ", (long)up.tv_sec, (long)(up.tv_nsec / 1000000));
    if (len < 0 || len >= (int)sizeof(line))
    {
        len = 0;
    }
    vsnprintf(line + len, sizeof(line) - (size_t)len, fmt, vl);
    n = strlen(line);
    while (n > (size_t)len && ('\n' == line[n - 1] || '\r' == line[n - 1]))
    {
        line[--n] = '\0';
    }
    if (n == (size_t)len)
    {
        return;
    }
    g_mutex_lock(&g_ring_lock);
    memcpy(g_ring[g_ring_count % LOG_RING_LINES], line, n + 1);
    g_ring_count = g_ring_count + 1;
    g_mutex_unlock(&g_ring_lock);
}

void LogRingAdd(const char *fmt, ...)
{
    va_list vl;
    va_start(vl, fmt);
    LogRingAddV(fmt, vl);
    va_end(vl);
}

/* "name 0x<hex>" into buf (async-signal-safe), the length */
static size_t LogHex(char *buf, const char *name, unsigned long v)
{
    static const char digits[] = "0123456789abcdef";
    size_t n = 0;
    int shift;
    while (*name)
    {
        buf[n++] = *name++;
    }
    buf[n++] = ' ';
    buf[n++] = '0';
    buf[n++] = 'x';
    for (shift = (int)(sizeof(v) * 8) - 4; shift >= 0; shift -= 4)
    {
        buf[n++] = digits[(v >> shift) & 0xF];
    }
    buf[n++] = ' ';
    return n;
}

/* the crash registers and the memory map: the place of the crash offline
 * (addr2line -e <module> <pc - module start>) - the unwinder of backtrace()
 * stops at the signal frame on ARM */
static void LogCrashPlace(int fd, const siginfo_t *si, const void *ucv)
{
    char line[160];
    size_t n = 0;
    char buf[1024];
    ssize_t r;
    ssize_t unused = 0;
    int maps;
    const ucontext_t *uc = (const ucontext_t *)ucv;
    n += LogHex(line + n, "fault", si ? (unsigned long)si->si_addr : 0);
#if defined(__arm__)
    n += LogHex(line + n, "pc", uc ? uc->uc_mcontext.arm_pc : 0);
    n += LogHex(line + n, "lr", uc ? uc->uc_mcontext.arm_lr : 0);
#elif defined(__x86_64__)
    n += LogHex(line + n, "pc", uc ? (unsigned long)uc->uc_mcontext.gregs[REG_RIP] : 0);
#elif defined(__aarch64__)
    n += LogHex(line + n, "pc", uc ? (unsigned long)uc->uc_mcontext.pc : 0);
    n += LogHex(line + n, "lr", uc ? (unsigned long)uc->uc_mcontext.regs[30] : 0);
#elif defined(__mips__)
    n += LogHex(line + n, "pc", uc ? (unsigned long)uc->uc_mcontext.pc : 0);
#else
    (void)uc;
#endif
    line[n++] = '\n';
    unused = write(fd, "registers: ", 11);
    unused = write(fd, line, n);
    maps = open("/proc/self/maps", O_RDONLY | O_CLOEXEC);
    if (maps >= 0)
    {
        unused = write(fd, "maps:\n", 6);
        while ((r = read(maps, buf, sizeof(buf))) > 0)
        {
            unused = write(fd, buf, (size_t)r);
        }
        close(maps);
    }
    (void)unused;
}

/* async-signal-safe: open / write / close only, no lock (crash handler) */
/* the ring into the file; bt: the call stack after it (crash signal) */
static void LogRingWriteBt(const char *head, gboolean bt, const siginfo_t *si, const void *uc)
{
    unsigned int count = g_ring_count;
    unsigned int i = count > LOG_RING_LINES ? count - LOG_RING_LINES : 0;
    ssize_t unused = 0;
    int fd = open(g_ring_path, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC | O_NOFOLLOW, 0600);
    if (fd < 0)
    {
        return;
    }
    unused = write(fd, head, strlen(head));
    for (; i < count; ++i)
    {
        /* strnlen: a slot written over while it is read (a crash during
         * the memcpy of LogRingAddV) has no NUL */
        const char *line = g_ring[i % LOG_RING_LINES];
        unused = write(fd, line, strnlen(line, LOG_RING_WIDTH));
        unused = write(fd, "\n", 1);
    }
    if (bt)
    {
        /* module(+offset): addr2line -e <module> <offset> on a build with
         * symbols; backtrace() was called once in LogInit, so libgcc is
         * loaded and nothing is allocated here */
        void *frames[48];
        int n = backtrace(frames, (int)(sizeof(frames) / sizeof(frames[0])));
        unused = write(fd, "backtrace:\n", 11);
        backtrace_symbols_fd(frames, n, fd);
        LogCrashPlace(fd, si, uc);
    }
    close(fd);
    (void)unused;
}

void LogRingWrite(const char *head)
{
    LogRingWriteBt(head, FALSE, NULL, NULL);
}

static void LogRingAtExit(void)
{
    /* exit() flushes stdio only after the atexit functions: the last
     * message (PLAYBACK_STOP) may still be in the buffer of stderr */
    fflush(stderr);
    g_mutex_lock(&g_ring_lock);
    LogRingWrite("gstplayer2: the last lines, end of the process\n");
    g_mutex_unlock(&g_ring_lock);
}

static void LogCrash(int sig, siginfo_t *si, void *uc)
{
    LogRingWriteBt("gstplayer2: the last lines, ended by a crash signal (see the kernel log)\n", TRUE, si, uc);
    (void)sig;
    /* SA_RESETHAND: the default action ends the process when the fault
     * comes again */
}

/* ---- stderr: the front end's messages also into the last lines ---- */

static char g_err_line[LOG_RING_WIDTH];
static size_t g_err_len = 0;

static void LogErrLine(void)
{
    g_err_line[g_err_len] = '\0';
    /* the JSON messages, not the answers to the position and byte counter
     * polls (every second) nor GStreamer's debug lines (-L) */
    if ('{' == g_err_line[0] && strncmp(g_err_line, "{\"J\"", 4) && strncmp(g_err_line, "{\"BR\"", 5))
    {
        LogRingAdd("%s", g_err_line);
    }
    g_err_len = 0;
}

/* the write function of stderr: the bytes to fd 2 at once (unchanged for
 * the front end), each line also into the ring; stdio locks the stream */
static ssize_t LogErrWrite(G_GNUC_UNUSED void *cookie, const char *buf, size_t size)
{
    size_t off = 0, i;
    while (off < size)
    {
        ssize_t w = write(STDERR_FILENO, buf + off, size - off);
        if (w < 0 && EINTR == errno)
        {
            continue;
        }
        if (w <= 0)
        {
            /* EPIPE (SIGPIPE ignored): the front end is gone, the line
             * still goes into the last lines */
            break;
        }
        off += (size_t)w;
    }
    for (i = 0; i < size; ++i)
    {
        if ('\n' == buf[i])
        {
            LogErrLine();
        }
        else if (g_err_len < sizeof(g_err_line) - 1)
        {
            g_err_line[g_err_len++] = buf[i];
        }
    }
    return (ssize_t)size;
}

/* a log path from the environment / the command line: absolute, no "..",
 * only the characters of a plain file name - copied into out */
static gboolean LogPathCopy(char *out, size_t size, const char *path)
{
    static const char allowed[] = "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789/._-+";
    size_t n = path ? strlen(path) : 0;
    if (n < 2 || n >= size || '/' != path[0] || strstr(path, "/../") || g_str_has_suffix(path, "/..") ||
        strspn(path, allowed) != n)
    {
        return FALSE;
    }
    memcpy(out, path, n + 1);
    return TRUE;
}

void LogInit(void)
{
    static const int signals[] = { SIGSEGV, SIGBUS, SIGFPE, SIGILL };
    cookie_io_functions_t io = { NULL, LogErrWrite, NULL, NULL };
    const char *path = getenv("GSTPLAYER2_LAST_LOG");
    FILE *err = fopencookie(NULL, "w", io);
    struct sigaction sa;
    size_t i;

    if (path && *path)
    {
        char checked[sizeof(g_ring_path)];
        if (LogPathCopy(checked, sizeof(checked), path))
        {
            memcpy(g_ring_path, checked, sizeof(g_ring_path));
        }
    }
    if (err)
    {
        setvbuf(err, NULL, _IOLBF, 4096);
        stderr = err;
    }
    /* a front end that closed its end of stderr: a write gives EPIPE
     * instead of ending the process without the last lines */
    signal(SIGPIPE, SIG_IGN);
    memset(&sa, 0, sizeof(sa));
    sa.sa_sigaction = LogCrash;
    sa.sa_flags = SA_RESETHAND | SA_SIGINFO;
    sigemptyset(&sa.sa_mask);
    for (i = 0; i < sizeof(signals) / sizeof(signals[0]); ++i)
    {
        sigaction(signals[i], &sa, NULL);
    }
    atexit(LogRingAtExit);
    {
        /* loads libgcc's unwinder now: in the crash handler it must not
         * allocate */
        void *frame[1];
        (void)backtrace(frame, 1);
    }
}

/* "-L KEY:VALUE" as exteplayer3; TRUE when it was one */
gboolean LogOption(const char *opt)
{
    const char *colon = opt ? strchr(opt, ':') : NULL;
    if (!colon)
    {
        return FALSE;
    }
    if (0 == strncmp(opt, "LOG_TIME:", 9))
    {
        int v = atoi(colon + 1);
        g_log_time = (v >= 0 && v <= 2) ? v : 0;
    }
    /* exteplayer3's other modules (FFMPEG_*, LINUXDVB_*, ...) have no
     * counterpart here: taken and left */
    return TRUE;
}

gboolean LogTimeOn(void)
{
    return g_log_time ? TRUE : FALSE;
}

/* a diagnostic line: always in the last lines, printed on stdout (with
 * the time) with -L LOG_TIME */
void LogDiag(const char *fmt, ...)
{
    char line[1536];
    va_list vl;
    va_start(vl, fmt);
    vsnprintf(line, sizeof(line), fmt, vl);
    va_end(vl);
    LogRingAdd("%s", line);
    if (g_log_time)
    {
        char stamp[32];
        LogStamp(stamp, sizeof(stamp));
        printf("%s %s\n", stamp, line);
        fflush(stdout);
    }
}

/* text for a {"log":...} line: the query of every URL left out (tokens,
 * signatures), quotes and backslashes escaped, no control characters */
static void LogNoteText(char *out, size_t size, const char *in)
{
    size_t n = 0;
    gboolean query = FALSE;
    for (; *in && n + 2 < size; ++in)
    {
        unsigned char c = (unsigned char)*in;
        if (query)
        {
            if (' ' == c || '\'' == c || '"' == c || ',' == c || ')' == c || '\n' == c)
            {
                query = FALSE;
            }
            else
            {
                continue;
            }
        }
        if ('?' == c)
        {
            query = TRUE;
            continue;
        }
        if (c < 0x20)
        {
            continue;
        }
        if ('"' == c || '\\' == c)
        {
            out[n++] = '\\';
        }
        out[n++] = (char)c;
    }
    out[n] = '\0';
}

/* an HTTP error of GStreamer (souphttpsrc: "error: Not Found (404), URL:
 * ...", the downloads of the adaptive demuxers): one {"log":...} line on
 * stdout, the same text at most once in 5 s */
static void LogHttpNote(const char *category, const char *text)
{
    static GMutex lock;
    static char last[512];
    static gint64 last_ms = 0;
    char note[512];
    char clean[512];
    gint64 now_ms;
    gboolean http = FALSE;
    const char *p;
    char *cut;

    if (!text || !category)
    {
        return;
    }
    if (!strstr(category, "soup") && !strstr(category, "demux") && !strstr(category, "download") &&
        !strstr(category, "hls") && !strstr(category, "dash"))
    {
        return;
    }
    /* without the debug part " (/usr/src/debug/...gstbasesrc.c(3187): ...
     * GstSoupHTTPSrc:...)" - its element name made every "Internal data
     * stream error" an HTTP note - and without ", Redirect to: (NULL)" */
    snprintf(clean, sizeof(clean), "%s", text);
    if (NULL != (cut = strstr(clean, ": /usr/src/")))
    {
        /* "Failed to download key to decrypt data: Service Unavailable:
         * /usr/src/...: /GstSoupHTTPSrc:souphttpsrc1:Service Unavailable
         * (503), URL: ..." - the text before the path and the message after
         * the element (/GstType:name:) */
        char *el = NULL;
        char *s;
        for (s = strstr(cut, "/Gst"); s; s = strstr(s + 1, "/Gst"))
        {
            el = s;
        }
        s = el ? strchr(el, ':') : NULL;
        s = s ? strchr(s + 1, ':') : NULL;
        if (s && s[1])
        {
            char *colon;
            *cut = '\0';
            /* "...decrypt data: Service Unavailable" - its last part is the
             * message again */
            if (NULL != (colon = strrchr(clean, ':')))
            {
                *colon = '\0';
            }
            memmove(clean + strlen(clean) + 2, s + 1, strlen(s + 1) + 1);
            memcpy(clean + strlen(clean), ": ", 2);
        }
        else
        {
            *cut = '\0';
        }
    }
    if (NULL != (cut = strstr(clean, " (/")))
    {
        *cut = '\0';
    }
    if (NULL != (cut = strstr(clean, ", Redirect to: (NULL)")))
    {
        memmove(cut, cut + strlen(", Redirect to: (NULL)"), strlen(cut + strlen(", Redirect to: (NULL)")) + 1);
    }
    text = clean;
    /* a status in brackets "(404)" / "status 404" / "HTTP" */
    for (p = strchr(text, '('); p && !http; p = strchr(p + 1, '('))
    {
        http = (p[1] >= '1' && p[1] <= '5' && g_ascii_isdigit(p[2]) && g_ascii_isdigit(p[3]) && ')' == p[4]);
    }
    if (!http && !strstr(text, "HTTP") && !strstr(text, "status code") && !strstr(text, "status 4") &&
        !strstr(text, "status 5"))
    {
        return;
    }
    LogNoteText(note, sizeof(note), text);
    now_ms = g_get_monotonic_time() / 1000;
    g_mutex_lock(&lock);
    if (strcmp(note, last) || now_ms - last_ms >= 5000)
    {
        snprintf(last, sizeof(last), "%s", note);
        last_ms = now_ms;
        printf("{\"log\":\"gst: %s\"}\n", note);
        fflush(stdout);
        LogRingAdd("{\"log\":\"gst: %s\"}", note);
    }
    g_mutex_unlock(&lock);
}

/* the player's stderr, line by line into the file */
static gpointer LogCopy(G_GNUC_UNUSED gpointer data)
{
    char buf[4096];
    GString *line = g_string_new(NULL);
    gboolean gone = FALSE; /* the front end closed its end (EPIPE) */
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
            while (!gone && off < n)
            {
                ssize_t w = write(g_log_err_fd, buf + off, (size_t)(n - off));
                if (w < 0 && EINTR == errno)
                {
                    continue;
                }
                if (w <= 0)
                {
                    /* the file still gets the lines */
                    gone = (w < 0 && EPIPE == errno);
                    break;
                }
                off += w;
            }
        }
        for (i = 0; i < n; ++i)
        {
            if ('\n' == buf[i])
            {
                char stamp[32];
                LogStamp(stamp, sizeof(stamp));
                g_mutex_lock(&g_log_lock);
                fprintf(g_log_file, "%s %s\n", stamp, line->str);
                fflush(g_log_file);
                g_mutex_unlock(&g_log_lock);
                g_string_truncate(line, 0);
            }
            else
            {
                /* no control characters in the file (a CR would start a
                 * line of its own in a viewer) */
                g_string_append_c(line, ((unsigned char)buf[i] < 0x20 && '\t' != buf[i]) ? ' ' : buf[i]);
            }
        }
    }
    g_string_free(line, TRUE);
    return NULL;
}

/* async-signal-safe: what the copy thread has not taken from the pipe yet
 * straight to the front end, before a signal handler writes its last line
 * and calls _exit (the thread does not get to it). The pipe becomes
 * non-blocking: the thread then ends at the next empty read, the process
 * ends right after. A chunk the thread has read but not yet written is
 * still lost. The --log file gets the bytes as they are (no time stamps). */
static gboolean LogWriteAll(int fd, const char *buf, ssize_t n)
{
    ssize_t off = 0;
    while (off < n)
    {
        ssize_t w = write(fd, buf + off, (size_t)(n - off));
        if (w <= 0)
        {
            return FALSE;
        }
        off += w;
    }
    return TRUE;
}

void LogDrainPipe(void)
{
    char buf[1024];
    int fd = g_log_pipe;
    gboolean front = TRUE;
    ssize_t n;
    if (fd < 0 || g_log_err_fd == STDERR_FILENO)
    {
        return;
    }
    (void)fcntl(fd, F_SETFL, fcntl(fd, F_GETFL) | O_NONBLOCK);
    while ((n = read(fd, buf, sizeof(buf))) > 0)
    {
        int file_fd = g_log_file_fd;
        if (front)
        {
            front = LogWriteAll(g_log_err_fd, buf, n);
        }
        if (file_fd >= 0)
        {
            (void)LogWriteAll(file_fd, buf, n);
        }
    }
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
        g_log_file_fd = -1;
        fclose(g_log_file);
        g_log_file = NULL;
    }
    g_mutex_unlock(&g_log_lock);
}

void LogStart(const char *path, int level)
{
    int p[2];
    char stamp[32];
    if (level >= 0)
    {
        g_log_level = level;
    }
    char checked[1024];
    if (!path || !*path || g_log_file)
    {
        return;
    }
    if (!LogPathCopy(checked, sizeof(checked), path))
    {
        fprintf(stderr, "{\"GST_WARNING\":{\"msg\":\"log file: an absolute path of letters, digits, / . _ - + only\"}}\n");
        return;
    }
    g_log_file = fopen(checked, "a");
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
    g_log_file_fd = fileno(g_log_file);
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
    char stamp[32];
    const gchar *text = gst_debug_message_get(message);
    /* the name without the object lock: GStreamer logs while it holds that
     * lock (gst_pad_add_probe), gst_object_get_name() then waited for good;
     * GStreamer's own log function reads it the same way */
    const gchar *obj = (object && GST_IS_OBJECT(object)) ? GST_OBJECT_NAME(object) : NULL;
    const gchar *cat = gst_debug_category_get_name(category);
    if (level > gst_debug_category_get_threshold(category))
    {
        return;
    }
    if (level <= GST_LEVEL_WARNING)
    {
        /* warnings and errors: in the last lines, an HTTP error also as a
         * {"log":...} line */
        LogRingAdd("gst %s %s %s:%d:<%s> %s", gst_debug_level_get_name(level), cat, file, line, obj ? obj : "",
                   text ? text : "");
        LogHttpNote(cat, text);
    }
    if (!g_gst_print || (int)level > g_log_level)
    {
        return;
    }
    LogStamp(stamp, sizeof(stamp));
    g_mutex_lock(&g_log_lock);
    if (g_log_file)
    {
        fprintf(g_log_file, "%s %-7s %-16s %s:%d:%s:<%s> %s\n", stamp, gst_debug_level_get_name(level),
                cat, file, line, function, obj ? obj : "", text ? text : "");
        fflush(g_log_file);
    }
    else
    {
        /* -L <level> without a file: on stderr as before, with -L LOG_TIME
         * starting with the time */
        fprintf(stderr, "%s%s%-7s %-16s %s:%d:%s:<%s> %s\n", g_log_time ? stamp : "", g_log_time ? " " : "",
                gst_debug_level_get_name(level), cat, file, line, function, obj ? obj : "", text ? text : "");
    }
    g_mutex_unlock(&g_log_lock);
}

void LogGst(void)
{
    const gchar *env = g_getenv("GST_DEBUG");
    if (!env || !*env)
    {
        /* warnings at least, for the last lines; printed up to the level of
         * -L (none without) */
        int threshold = MAX(g_log_level, (int)GST_LEVEL_WARNING);
        gst_debug_set_active(TRUE);
        gst_debug_set_default_threshold((GstDebugLevel)MIN(threshold, (int)GST_LEVEL_MEMDUMP));
        gst_debug_remove_log_function(gst_debug_log_default);
        g_gst_print = (g_log_level > 0);
    }
    else if (g_log_file)
    {
        /* GST_DEBUG as given, into the file, not on the front end's stderr */
        gst_debug_remove_log_function(gst_debug_log_default);
        g_gst_print = TRUE;
        g_log_level = (int)GST_LEVEL_MEMDUMP;
    }
    else
    {
        /* GST_DEBUG on stderr by GStreamer itself, the ring takes the
         * warnings */
        g_gst_print = FALSE;
    }
    gst_debug_add_log_function(LogGstLine, NULL, NULL);
}
