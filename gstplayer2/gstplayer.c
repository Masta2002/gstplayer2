/*
 * gstplayer2: the front end - options, commands on stdin, the main loop;
 * the playback itself is gst-backend.c (GStreamer)
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 2 of the License, or
 * (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program; if not, write to the Free Software
 * Foundation, Inc., 59 Temple Place, Suite 330, Boston, MA 02111-1307 USA
 *
 */
#include <errno.h>
#include <limits.h>
#include <math.h>
#include <poll.h>
#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#include <sys/types.h>
#include <sys/stat.h>
#include <fcntl.h>
#include <unistd.h>
#include <getopt.h>
#include <ctype.h>

#include "gst-backend.h"
#include "log.h"

static int g_pfd[2] = {-1, -1}; /* wakes up the poll() of the main loop: a new message on the gst bus */

static void SigHandler (int signum)
{
   /* only async-signal-safe calls: the signal can interrupt the main thread
    * inside a GStreamer call that holds a lock a stop would wait for */
   static const char msg[] = "{\"PLAYBACK_STOP\":{\"sts\":0, \"ctrl-c\":1}}\n";
   ssize_t ret;
   LogDrainPipe(); /* --log: the lines before it first */
   ret = write(g_log_err_fd, msg, sizeof(msg) - 1);
   LogRingWrite("gstplayer2: the last lines, ended by SIGINT\n");
   (void)signum;
   (void)ret;
   _exit(GP2_EXIT_CTRL_C);
}

/* an assertion in GStreamer (g_assert -> abort, e.g. tsdemux with Opus 7.1
 * in TS): said as an error the front end shows, instead of a dead player.
 * Exit code 10 when the stream never opened (as a failed open), else 1. */
static void AbortHandler(int signum)
{
   static const char msg[] = "{\"GST_ERROR\":{\"msg\":\"GStreamer aborted (an assertion in a plugin)\",\"code\":0,"
                             "\"domain\":\"core\",\"src\":\"\",\"http\":0,\"fatal\":1}}\n"
                             "{\"PLAYBACK_STOP\":{\"sts\":-1, \"abort\":1}}\n";
   ssize_t ret;
   LogDrainPipe();
   ret = write(g_log_err_fd, msg, sizeof(msg) - 1);
   LogRingWrite("gstplayer2: the last lines, ended by an assertion in GStreamer (SIGABRT)\n");
   (void)signum;
   (void)ret;
   _exit(backend_is_opened() ? GP2_EXIT_ERROR : GP2_EXIT_OPEN_FAILED);
}

/* ---- log aids: the start summary, the status line (log.c) ---- */

static void LogReadFirstLine(const char *path, char *buf, size_t size)
{
    FILE *f = fopen(path, "r");
    buf[0] = '\0';
    if (!f)
    {
        return;
    }
    if (!fgets(buf, (int)size, f))
    {
        buf[0] = '\0';
    }
    fclose(f);
    for (char *c = buf; *c; ++c)
    {
        if ('\r' == *c || '\n' == *c)
        {
            *c = '\0';
            break;
        }
    }
}

/* the name and version of the plugin of an element, "-" when it is missing */
static void LogFactory(GString *out, const char *name)
{
    GstElementFactory *f = gst_element_factory_find(name);
    if (!f)
    {
        g_string_append_printf(out, " %s -", name);
        return;
    }
    {
        GstPlugin *p = gst_plugin_feature_get_plugin(GST_PLUGIN_FEATURE(f));
        g_string_append_printf(out, " %s %s", name, p ? gst_plugin_get_version(p) : "?");
        if (p)
        {
            gst_object_unref(p);
        }
    }
    gst_object_unref(f);
}

/* a URL for the start summary: scheme://host[:port]/.../<last path element>,
 * no user info, no query - Xtream URLs carry the account in the path
 * (/live/USER/PASS/1.ts), the last lines get posted in forums */
static void LogUrl(GString *out, const char *url)
{
    const char *scheme_end = strstr(url, "://");
    const char *auth = scheme_end + 3;
    size_t auth_len;
    const char *path;
    size_t path_len;
    const char *last;
    const char *p;

    /* user:pass@: up to the last '@' before the query - a password may
     * hold a '/' ("user:pa/ss@host") */
    for (p = auth; *p && '?' != *p; ++p)
    {
        if ('@' == *p)
        {
            auth = p + 1;
        }
    }
    auth_len = strcspn(auth, "/?#");
    path = auth + auth_len;
    path_len = strcspn(path, "?#");
    last = path;
    for (p = path; p < path + path_len; ++p)
    {
        if ('/' == *p)
        {
            last = p;
        }
    }
    g_string_append_printf(out, " %.*s://%.*s%s%.*s", (int)(scheme_end - url), url, (int)(path - auth), auth,
                           (last > path) ? "/..." : "", (int)(path + path_len - last), last);
}

/* One line at the start: player and GStreamer version, box, audio output
 * mode, the elements that decide how a stream plays, the GSTPLAYER2_* /
 * GST_* environment and the arguments (options as they are, URLs as
 * scheme://host/.../<last path element>, header names without their value,
 * other values as "..." - cookies and keys stay out). In the last lines
 * always, printed with -L LOG_TIME. */
static void LogStartSummary(int argc, char *argv[], int ver, int pb3)
{
    extern char **environ;
    char model[64], ac3[32];
    GString *line = g_string_new(NULL);
    int i;

    LogReadFirstLine("/proc/stb/info/vumodel", model, sizeof(model));
    if (!model[0])
    {
        LogReadFirstLine("/proc/stb/info/model", model, sizeof(model));
    }
    if (!model[0])
    {
        LogReadFirstLine("/proc/stb/info/boxtype", model, sizeof(model));
    }
    LogReadFirstLine("/proc/stb/audio/ac3", ac3, sizeof(ac3));
    {
        g_autofree gchar *gst = gst_version_string();
        g_string_append_printf(line, "start: gstplayer2 %d, %s, box %s, ac3 %s, %s, elements", ver, gst,
                               model[0] ? model : "-", ac3[0] ? ac3 : "-", pb3 ? "playbin3" : "playbin");
    }
    LogFactory(line, "dvbvideosink");
    LogFactory(line, "dvbaudiosink");
    LogFactory(line, "hlsdemux");
    LogFactory(line, "hlsdemux2");
    LogFactory(line, "dashdemux");
    LogFactory(line, "souphttpsrc");
    g_string_append(line, ", env");
    for (i = 0; environ && environ[i]; ++i)
    {
        if (0 == strncmp(environ[i], "GSTPLAYER2_", 11) || 0 == strncmp(environ[i], "GST_DEBUG", 9))
        {
            g_string_append_printf(line, " %s", environ[i]);
        }
    }
    g_string_append(line, ", args");
    for (i = 1; i < argc; ++i)
    {
        const char *arg = argv[i];
        if ('-' == arg[0])
        {
            g_string_append_printf(line, " %.*s", (int)strcspn(arg, "="), arg);
        }
        else if (i > 1 && 0 == strcmp(argv[i - 1], "-H"))
        {
            /* a header: its name (a Referer / Cookie value stays out) */
            g_string_append_printf(line, " %.*s=...", (int)strcspn(arg, "="), arg);
        }
        else if (strstr(arg, "://"))
        {
            LogUrl(line, arg);
        }
        else if ('/' == arg[0])
        {
            /* a local file: the path */
            g_string_append_printf(line, " %s", arg);
        }
        else
        {
            g_string_append(line, " ...");
        }
    }
    LogDiag("%s", line->str);
    g_string_free(line, TRUE);
}

/* every 5 s while playing: in the last lines, printed with -L LOG_TIME */
static void LogStatusTick(void)
{
    static gint64 next_ms = 0;
    gint64 now_ms = g_get_monotonic_time() / 1000;
    char status[256];
    if (now_ms < next_ms || !backend_get_playback_info()->isPlaying)
    {
        return;
    }
    next_ms = now_ms + 5000;
    backend_log_status(status, sizeof(status));
    LogDiag("status: %s", status);
}

/* wait for a command on stdin or a message on the bus (the bus sync handler
 * writes to g_pfd): 1 = stdin, 2 = bus, 0 = timeout / interrupted, -1 =
 * stdin unusable (POLLERR / POLLNVAL: as EOF) */
static int WaitForCommand(void)
{
    struct pollfd fds[2] = {
        { .fd = STDIN_FILENO, .events = POLLIN },
        { .fd = g_pfd[0], .events = POLLIN },
    };

    /* 1 s, shorter while fast forward / rewind, a waiting seek, an early
     * EOS or closed captions run (backend_poll_interval_ms) */
    if (poll(fds, 2, backend_poll_interval_ms()) <= 0)
    {
        return 0;
    }
    if (fds[1].revents & POLLIN)
    {
        char tmp[64];
        while (read(g_pfd[0], tmp, sizeof(tmp)) > 0)
        {
            /* empty the pipe */
        }
        return 2;
    }
    if (fds[0].revents & (POLLIN | POLLHUP))
    {
        return 1;
    }
    if (fds[0].revents & (POLLERR | POLLNVAL))
    {
        return -1;
    }
    return 0;
}

/* one command line from stdin (non-blocking): 1 = a line in line (without
 * the '\n'), 0 = none complete yet, -1 = EOF or a read error (EIO, EBADF).
 * The bytes are collected until the '\n': a command written in two pieces
 * stays one (fgets on a non-blocking stdin gave the first piece on EAGAIN),
 * a line longer than the buffer is dropped whole. A last line without '\n'
 * before EOF still counts. */
static int ReadCommandLine(char *line, size_t size)
{
    static char acc[1024];
    static size_t len = 0;
    static gboolean skipping = FALSE; /* the rest of an overlong line */
    static gboolean ended = FALSE;

    for (;;)
    {
        char *nl = memchr(acc, '\n', len);
        ssize_t r;
        if (nl)
        {
            size_t n = (size_t)(nl - acc);
            gboolean drop = skipping || n >= size;
            if (!drop)
            {
                memcpy(line, acc, n);
                line[n] = '\0';
            }
            skipping = FALSE;
            len -= n + 1;
            memmove(acc, nl + 1, len);
            if (drop)
            {
                continue;
            }
            return 1;
        }
        if (ended)
        {
            if (len > 0 && !skipping && len < size)
            {
                memcpy(line, acc, len);
                line[len] = '\0';
                len = 0;
                return 1;
            }
            len = 0;
            return -1;
        }
        if (len == sizeof(acc))
        {
            /* no '\n' in 1024 bytes: no command of ours, dropped up to
             * its end */
            len = 0;
            skipping = TRUE;
        }
        r = read(STDIN_FILENO, acc + len, sizeof(acc) - len);
        if (r > 0)
        {
            len += (size_t)r;
            continue;
        }
        if (r < 0 && EINTR == errno)
        {
            continue;
        }
        if (r < 0 && (EAGAIN == errno || EWOULDBLOCK == errno))
        {
            return 0;
        }
        /* 0: EOF; EIO, EBADF: as EOF (it looped at 100 % CPU) */
        ended = TRUE;
    }
}

/* fd 0..2 closed at the start: /dev/null on them, before any other fd is
 * made - the wake pipe got fd 0 and was taken for stdin */
static void GuardStdFds(void)
{
    int fd;
    for (fd = 0; fd <= 2; ++fd)
    {
        if (fcntl(fd, F_GETFD) < 0 && EBADF == errno)
        {
            /* the lowest free fd: this one, the ones below are open */
            int n = open("/dev/null", (0 == fd) ? O_RDONLY : O_WRONLY);
            if (n >= 0 && n != fd)
            {
                close(n);
            }
        }
    }
}

static void InitInOut(void)
{
    static char buff_stderr[2048];
    static char buff_stdout[2048];
    memset( buff_stderr, '\0', sizeof(buff_stderr));
    memset( buff_stdout, '\0', sizeof(buff_stdout));

    setvbuf(stderr, buff_stderr, _IOLBF, sizeof(buff_stderr));
    setvbuf(stdout, buff_stdout, _IOLBF, sizeof(buff_stdout));

    /* the command reads must not block (ReadCommandLine) */
    int flags = fcntl(STDIN_FILENO, F_GETFL, 0);
    fcntl(STDIN_FILENO, F_SETFL, flags | O_NONBLOCK);

    /* Make read and write ends of g_pfd nonblocking */
    if (pipe(g_pfd) < 0)
    {
        /* without it the main loop cannot wait for gst messages */
        perror("gstplayer: pipe");
        exit(GP2_EXIT_ERROR);
    }
    flags = fcntl(g_pfd[0], F_GETFL);
    fcntl(g_pfd[0], F_SETFL, flags | O_NONBLOCK); /* Make read end nonblocking */

    flags = fcntl(g_pfd[1], F_GETFL);
    fcntl(g_pfd[1], F_SETFL, flags | O_NONBLOCK); /* Make write end nonblocking */
}

static StrPair_t **AddHeader(StrPair_t **vector, const char *headerString)
{
    int cnt;
    const char *ptr = strchr(headerString, '=');
    StrPair_t *headerField = NULL;

    if (ptr)
    {
        /* key=value; GLib aborts when out of memory instead of returning NULL */
        headerField = g_new0(StrPair_t, 1);
        headerField->pKey = g_strndup(headerString, ptr - headerString);
        headerField->pVal = g_strdup(ptr + 1);
    }
    if (headerField)
    {

        if (vector != NULL)
        {
            for (cnt = 0; vector[cnt]; cnt++)
                ;
            ++cnt;
        }
        else
            cnt = 1;

        vector = g_renew(StrPair_t *, vector, cnt + 1);

        vector[cnt-1] = headerField;
        vector[cnt] = NULL;
    }
    return vector;
}

static int HandleTracks(const char *argvBuff)
{
    int commandRetVal = 0;

    switch (argvBuff[1])
    {
        case 'l':
        {
            int num = 0;
            backend_get_tracks_list(argvBuff[0], &num);
            break;
        }
        case 'c':
        {
            backend_get_current_track(argvBuff[0]);
            break;
        }
        default:
        {
            /* switch command: audio and subtitle tracks */
            if ('a' == argvBuff[0] || 's' == argvBuff[0])
            {
                /* the answer names the type by a constant, never by the input */
                const char type = ('a' == argvBuff[0]) ? 'a' : 's';
                int id = -2;
                int pos = -1;
                if ('i' == argvBuff[1])
                {
                    /* "ai<n>" / "si<n>": the n-th entry of the list (exteplayer3) */
                    if (1 == sscanf(argvBuff + 2, "%d", &pos))
                    {
                        id = backend_track_id_at(type, pos);
                    }
                }
                else
                {
                    sscanf(argvBuff+1, "%d", &id);
                }
                /* s-1: subtitles off (also the closed captions), as exteplayer3 */
                if(id >= 0 || ('s' == type && -1 == id))
                {
                    commandRetVal = backend_set_track(type, id);
                    fprintf(stderr, "{\"%s\":{\"id\":%d,\"sts\":%d}}\n", ('a' == type) ? "a_s" : "s_s", id, commandRetVal);
                }
            }
            break;
        }
    }

    return commandRetVal;
}

/* a whole number: TRUE and *out set only when all of str is one (atoi took
 * "abc" for 0 and "12x" for 12) */
static gboolean ParseInt(const char *str, int *out)
{
    char *end = NULL;
    long val;
    if (!str || !*str)
    {
        return FALSE;
    }
    errno = 0;
    val = strtol(str, &end, 10);
    if (errno || end == str || *end || val < INT_MIN || val > INT_MAX)
    {
        return FALSE;
    }
    *out = (int)val;
    return TRUE;
}

/* q / stdin closed before the stream opened (no preroll yet): exteplayer3
 * exits with 11 then; the stop gets 1 s (backend_stop_opening) */
static int StopWhileOpening(const gboolean eof)
{
    fprintf(stderr, "{\"PLAYBACK_STOP\":{\"sts\":0, \"opening\":1%s}}\n", eof ? ", \"eof\":1" : "");
    (void)backend_stop_opening();
    return GP2_EXIT_QUIT_OPENING;
}

static void PrintUsage(void)
{
    printf("Usage: gstplayer filePath [-i audio-track index] [-l is-live (0|1)] [-t download-timeout (ms)] "
           "[-r ring-buffer-max-size (KB) ] [-s buffer-size (KB) ] [-d buffer-duration (seconds) ] [-p buffer-path] "
           "[-H http-header] [-v videosink] [-a audiosink] [-e] [-M max-video WxH (DASH)] [--start seconds] "
           "[--playbin3|--playbin] [--key kid:key]... [-L level] [--log file] "
           "[-G dir (picture subtitles as PNG files)] [-W window WxH (1280x720)] [-x audio-uri]\n");
}

/* the commands of the front end until playback ends; the exit code */
static int RunCommandLoop(const char *fileArg)
{
    char argvBuff[1024] = { 0 };
    int commandRetVal = 0;   /* backend_play() said 0 */
    int retCode = 0;
    gboolean stdinGone = FALSE;

    gboolean quit = FALSE;
    while(backend_get_playback_info()->isPlaying)
    {
        backend_gst_poll();
        LogStatusTick();

        /* stdin is non-blocking: returns at once when no line is complete */
        int got = ReadCommandLine(argvBuff, sizeof(argvBuff));
        if (got <= 0)
        {
            if (got < 0 || stdinGone)
            {
                /* the front end is gone (stdin closed): stop like on "q";
                 * poll() would report stdin readable forever */
                quit = TRUE;
                if (!backend_is_opened())
                {
                    retCode = StopWhileOpening(TRUE);
                    break;
                }
                commandRetVal = backend_stop();
                fprintf(stderr, "{\"PLAYBACK_STOP\":{\"sts\":%d, \"eof\":1}}\n", commandRetVal);
                break;
            }
            /* wait for a command or a gst message, at most
             * backend_poll_interval_ms(); POLLERR / POLLNVAL on stdin
             * ends it as EOF on the next turn */
            stdinGone = (WaitForCommand() < 0);
            continue;
        }

        if(0 == argvBuff[0])
        {
            continue;
        }

        switch(argvBuff[0])
        {
        case 'v':
        case 'a':
        case 's':
        {
            HandleTracks(argvBuff);
            break;
        }
        case 'i':
        {
            /* as exteplayer3: the state on request */
            backend_send_playback_info();
            break;
        }
        case 'q':
        {
            quit = TRUE;
            if (!backend_is_opened())
            {
                retCode = StopWhileOpening(FALSE);
                break;
            }
            commandRetVal = backend_stop();
            fprintf(stderr, "{\"PLAYBACK_STOP\":{\"sts\":%d}}\n", commandRetVal);
            break;
        }
        case 'c':
        {
            if ('l' == argvBuff[1])
            {
                /* cl: the chapter list again */
                backend_send_chapters();
                break;
            }
            commandRetVal = backend_resume();
            fprintf(stderr, "{\"PLAYBACK_CONTINUE\":{\"sts\":%d}}\n", commandRetVal);
            break;
        }
        case 'p':
        {
            commandRetVal = backend_pause();
            fprintf(stderr, "{\"PLAYBACK_PAUSE\":{\"sts\":%d}}\n", commandRetVal);
            break;
        }
        case 'm':
        {
            /* slow motion m<N>: 1/N of the speed */
            int ratio = 0;
            /* without a number: no command (as every other invalid one) */
            if (1 != sscanf(argvBuff+1, "%d", &ratio))
            {
                break;
            }
            commandRetVal = (ratio > 1) ? backend_set_speed(1.0f / (float)ratio) : backend_set_speed(1.0f);
            fprintf(stderr, "{\"PLAYBACK_SLOWMOTION\":{\"speed\":%d, \"sts\":%d}}\n", ratio, commandRetVal);
            break;
        }
        case 'f':
        {
            int speed = 0;
            if (1 != sscanf(argvBuff+1, "%d", &speed))
            {
                break;
            }
            if (0 == speed)
            {
                /* f0 as f1, normal speed (a rate 0 seek is refused by
                 * GStreamer with a critical) */
                speed = 1;
            }

            commandRetVal = backend_set_speed(speed);
            fprintf(stderr, "{\"PLAYBACK_FASTFORWARD\":{\"speed\":%d, \"sts\":%d}}\n", speed, commandRetVal);
            break;
        }
        case 'b':
        {
            /* rewind b<N>: N times backwards (it fell through to "g") */
            int speed = 0;
            if (1 != sscanf(argvBuff+1, "%d", &speed))
            {
                break;
            }
            if (speed < 0)
            {
                speed = -speed;
            }
            commandRetVal = (speed > 0) ? backend_set_speed(-(float)speed) : -1;
            fprintf(stderr, "{\"PLAYBACK_FASTBACKWARD\":{\"speed\":%d, \"sts\":%d}}\n", speed, commandRetVal);
            break;
        }
        case 'g':
        {
            double gotoPos = 0.0;
            double length  = 0.0;
            int lengthInt  = 0;
            double seconds = 0.0;
            unsigned char force = ('f' == argvBuff[1]) ? 1 : 0; // f - force, c - check
            /* a - like c, the keyframe at or after the position ("seekms") */
            unsigned char after = ('a' == argvBuff[1]) ? 1 : 0;

            /* seconds with a fraction (gf123.456), "seekms"; without a
             * number no seek to 0, no nan / inf ("sec":nan is no JSON) and
             * nothing beyond 10^9 s (the cast to ms) */
            if (1 != sscanf(argvBuff+2, "%lf", &gotoPos) || !isfinite(gotoPos) || gotoPos > 1e9 || gotoPos < -1e9)
            {
                break;
            }
            if(0 <= gotoPos || force)
            {
                commandRetVal = backend_query_duration(&length);
                fprintf(stderr, "{\"PLAYBACK_LENGTH\":{\"length\":%lf, \"sts\":%d}}\n", length, commandRetVal);

                lengthInt = (int)length;
                if(10 <= lengthInt || force)
                {
                    seconds = gotoPos;
                    if(!force && gotoPos >= lengthInt)
                    {
                        seconds = lengthInt - 10;
                    }

                    commandRetVal = backend_seek_absolute_snap(seconds, after);
                    if (after || seconds != (double)(long long)seconds)
                    {
                        /* "seekms" as exteplayer3: the target in ms and the
                         * keyframe direction for a fraction or "ga" */
                        fprintf(stderr, "{\"PLAYBACK_SEEK_ABS\":{\"sec\":%f, \"ms\":%lld, \"after\":%d, \"sts\":%d}}\n",
                                seconds, (long long)(seconds * 1000.0 + 0.5), after, commandRetVal);
                    }
                    else
                    {
                        fprintf(stderr, "{\"PLAYBACK_SEEK_ABS\":{\"sec\":%f, \"sts\":%d}}\n", seconds, commandRetVal);
                    }
                }
            }
            break;
        }
        case 'k':
        {
            int seek = 0;
            double length = 0;
            int lengthInt = 0;
            double seconds = 0;
            int64_t currentMSec = 0;
            unsigned char force = ('f' == argvBuff[1]) ? 1 : 0; // f - force, c - check

            if (1 != sscanf(argvBuff+2, "%d", &seek))
            {
                break;
            }

            commandRetVal = backend_query_position(&currentMSec);
            if(0 == commandRetVal)
            {
                fprintf(stderr, "{\"J\":{\"ms\":%lld}}\n", (long long)currentMSec);
            }
            if(0 == commandRetVal || force)
            {
                int CurrentSec = (int) (currentMSec/1000);

                commandRetVal = backend_query_duration(&length);
                fprintf(stderr, "{\"PLAYBACK_LENGTH\":{\"length\":%lf, \"sts\":%d}}\n", length, commandRetVal);

                lengthInt = (int)length;
                if(10 <= lengthInt || force )
                {
                    /* in 64 bits: kc2147483647 overflowed an int */
                    gint64 ergSec = (gint64)CurrentSec + seek;
                    if(!force && 0 > ergSec)
                    {
                        seconds = 0; /* jump to start position */
                    }
                    else if(!force && ergSec >= lengthInt)
                    {
                        /* 5 s before the end, but never backwards: already
                         * there, it stays where it is */
                        seconds = lengthInt - 5;
                        if(seconds < CurrentSec)
                        {
                            seconds = CurrentSec;
                        }
                    }
                    else
                    {
                        seconds = (double)ergSec;
                    }
                    commandRetVal = backend_seek_absolute(seconds);
                    fprintf(stderr, "{\"PLAYBACK_SEEK\":{\"sec\":%lf, \"sts\":%d}}\n", seconds, commandRetVal);
                }
            }
            break;
        }
        case 'l':
        {
            /* the length on request, as exteplayer3 (E2iPlayer asks every
             * second: a growing ifd:// file, a live window); before the
             * open no answer - an unknown length in the preroll is no 0 -,
             * after it 0 for an unknown one (live): ServiceApp asks every
             * 0.5 s until it gets a 0. A failed query (a reseek, restart
             * or preroll) is no 0: the length sent last, if any */
            double length = 0;
            commandRetVal = backend_query_duration(&length);
            if (0 != commandRetVal && backend_is_opened() && 0 == backend_last_length(&length))
            {
                commandRetVal = 0;
            }
            if (0 == commandRetVal && (length > 0 || backend_is_opened()))
            {
                fprintf(stderr, "{\"PLAYBACK_LENGTH\":{\"length\":%lf, \"sts\":0}}\n", length > 0 ? length : 0.0);
            }
            break;
        }
        case 'j':
        {
            int64_t currentMSec = 0;
            commandRetVal = backend_query_position(&currentMSec);
            if (0 == commandRetVal)
            {
                fprintf(stderr, "{\"J\":{\"ms\":%lld}}\n", (long long)currentMSec);
            }
            break;
        }
        case 't':
        {
            unsigned long long timeout = 0;
            if( 1 == sscanf(argvBuff+1, "%llu", &timeout))
            {
                backend_set_download_timeout(timeout);
            }
            break;
        }
        default:
        {
            break;
        }
        }
    }
    if (!quit && !backend_is_opened())
    {
        /* an error (HTTP 404, a missing file, no demuxer) or the end
         * before the first preroll: the open failed, exteplayer3 sends
         * PLAYBACK_OPEN with sts < 0 and exits with 10 */
        g_autofree gchar *escapedFile = json_escape(fileArg);
        fprintf(stderr, "{\"PLAYBACK_OPEN\":{\"OutputName\":\"gstreamer\", \"file\":\"%s\", \"sts\":-1}}\n", escapedFile);
        retCode = GP2_EXIT_OPEN_FAILED;
    }
    return retCode;
}

int main(int argc,char* argv[])
{

    int audioTrackIdx = -1;
    int audioTrackSts = -1;
    int commandRetVal = -1;
    int retCode = 0;

    gchar *filename = NULL;

    gchar *videoSinkName = NULL;
    gchar *audioSinkName = NULL;

    gchar *downloadBufferPath = NULL;
    gint ringBufferMaxSize = 0;

    gint bufferDuration = -1;
    gint bufferSize = -1;
    gint downloadTimeout = -1;
    gint isLive = -1;
    gint dashMaxWidth = 0;
    gint dashMaxHeight = 0;

    gboolean subtitlesEnabled = FALSE;

    StrPair_t **pHeaderFields = NULL;

    /* closed fd 0..2: /dev/null, before any fd of our own is made */
    GuardStdFds();
    /* the last lines of the process (log.c), before the first message */
    LogInit();
    printf("%s >\n", __FILE__);
    /* GSTPLAYER2_LOG=<file>: from the very first line (--log / -L below) */
    LogStart(getenv("GSTPLAYER2_LOG"), -1);
    signal(SIGINT, SigHandler);
    signal(SIGABRT, AbortHandler);
    /* inform client that we can handle additional commands */
    int ver = 10045;
    /* the same feature keys as EPLAYER3_EXTENDED: start = --start, c_l = the
     * chapter list (and the command cl), seekms = gf/gc with a fraction and
     * ga<seconds> (keyframe at or after); playbin3 = --playbin3; drmkey =
     * --key kid:key (CENC, as exteplayer3); gsub = -G / -W (PGS, DVB, DVD
     * subtitles as PNG files and s_a, as exteplayer3 -G); xaudio = -x <uri>
     * and "&suburi=" (the sound from a separate stream, as exteplayer3 -x) */
    fprintf(stderr, "{\"GSTPLAYER_EXTENDED\":{\"version\":%d,\"gst_ver_major\":%d,\"start\":1,\"c_l\":1,\"seekms\":1,\"playbin3\":1,\"drmkey\":1,\"gsub\":1,\"xaudio\":1}}\n", ver, GST_VERSION_MAJOR);

    int c;
    opterr = 0;

    int usedArgs = 2;
    if(usedArgs > argc)
    {
        PrintUsage();
        exit(GP2_EXIT_ERROR);
    }
    filename = g_strdup(argv[1]);

    static const struct option longOptions[] = {
        {"start", required_argument, NULL, 'S'},
        {"playbin3", no_argument, NULL, '3'},
        {"playbin", no_argument, NULL, '2'},
        {"key", required_argument, NULL, 'K'},
        {"log", required_argument, NULL, 'O'},
        {NULL, 0, NULL, 0}
    };
    const char *graphicSubDir = NULL;
    const char *graphicSubSize = NULL;
    const char *audioUri = NULL;
    double startSeconds = 0.0;
    /* playbin unless --playbin3 (--playbin = default, explicit);
     * GSTPLAYER2_PLAYBIN3=1 / =0 for front ends that cannot pass options */
    int usePlaybin3 = 0;
    {
        int env = 0;
        if (ParseInt(getenv("GSTPLAYER2_PLAYBIN3"), &env))
        {
            usePlaybin3 = env > 0 ? 1 : 0;
        }
    }
    while ((c = getopt_long (argc-1, argv+1, "i:r:s:d:p:t:l:v:a:eH:M:L:G:W:x:", longOptions, NULL)) != -1)
        switch (c)
        {
        case 'x':
            /* -x <uri>: the sound from a separate stream (exteplayer3 -x) */
            audioUri = optarg;
            break;
        case '3':
            usePlaybin3 = 1;
            break;
        case '2':
            usePlaybin3 = 0;
            break;
        case 'K':
            /* CENC content key (ClearKey), as exteplayer3 --key */
            if (0 != backend_add_key(optarg))
            {
                printf("Invalid --key value '%s'\n", optarg);
                exit(GP2_EXIT_ERROR);
            }
            break;
        case 'O':
            /* --log <file>: the JSON lines and GStreamer's debug output */
            LogStart(optarg, -1);
            break;
        case 'G':
            /* -G <dir>: picture subtitles as PNG files (exteplayer3 -G) */
            graphicSubDir = optarg;
            break;
        case 'W':
            /* -W <w>x<h>: the window they are scaled to (exteplayer3: -W / -H,
             * -H is an HTTP header here) */
            graphicSubSize = optarg;
            break;
        case 'L':
        {
            /* -L <level> as exteplayer3: GStreamer's debug level 0..9;
             * -L KEY:VALUE as exteplayer3 (LOG_TIME:1|2) */
            int level = 0;
            if (LogOption(optarg))
            {
                break;
            }
            if (ParseInt(optarg, &level) && level >= 0)
            {
                LogStart(NULL, level);
            }
            break;
        }
        case 'S':
        {
            char *end = NULL;
            startSeconds = strtod(optarg, &end);
            if (end == optarg || *end || startSeconds < 0)
            {
                /* the same answer as exteplayer3 */
                printf("Invalid --start value '%s'\n", optarg);
                exit(GP2_EXIT_ERROR);
            }
            break;
        }
        /* a number that is none keeps the default (as before for -r/-s/-d/-t;
         * -i abc was track 0, -l abc was 0) */
        case 'i':
            if (!ParseInt(optarg, &audioTrackIdx))
                audioTrackIdx = -1;
            break;
        case 'r':
            (void)ParseInt(optarg, &ringBufferMaxSize);
            break;
        case 's':
            (void)ParseInt(optarg, &bufferSize);
            break;
        case 'd':
            (void)ParseInt(optarg, &bufferDuration);
            break;
        case 'p':
            downloadBufferPath = g_strdup(optarg);
            break;
        case 't':
            (void)ParseInt(optarg, &downloadTimeout);
            break;
        case 'l':
        {
            int live = 0;
            if (ParseInt(optarg, &live))
                isLive = live ? 1 : 0;
            break;
        }
        case 'v':
            videoSinkName = g_strdup(optarg);
            break;
        case 'a':
            audioSinkName = g_strdup(optarg);
            break;
        case 'e':
            subtitlesEnabled = TRUE;
            break;
        case 'H':
            pHeaderFields = AddHeader(pHeaderFields, optarg);
            break;
        case 'M':
            if (2 != sscanf(optarg, "%dx%d", &dashMaxWidth, &dashMaxHeight))
            {
                dashMaxWidth = dashMaxHeight = 0;
            }
            break;
        case '?':
        default:
            PrintUsage();
            exit(GP2_EXIT_ERROR);
        }
    {
        /* "<video>&suburi=<audio>": the form of servicemp3 that ServiceApp
         * passes on as it is (YouTube plugin); exteplayer3 gets it split
         * into the file and -x. The whole url was refused by the server
         * (403: a signed url with a second one appended) */
        char *sub = strstr(filename, "&suburi=");
        if (sub)
        {
            if (!audioUri)
            {
                audioUri = sub + 8;
            }
            *sub = '\0';
        }
    }
    if (graphicSubDir)
    {
        if (0 != backend_set_graphic_subtitles(graphicSubDir, graphicSubSize))
        {
            printf("Invalid -G / -W value '%s' '%s'\n", graphicSubDir, graphicSubSize ? graphicSubSize : "");
            exit(GP2_EXIT_ERROR);
        }
        /* the subtitle sink takes their buffers */
        subtitlesEnabled = TRUE;
    }

    InitInOut();
    backend_init(&argc, &argv, g_pfd[1]);
    LogGst();
    LogStartSummary(argc, argv, ver, usePlaybin3);
    if (isLive != -1)
        backend_set_is_live(isLive);
    if (downloadTimeout != -1)
        backend_set_download_timeout(downloadTimeout);
    backend_set_dash_max_video(dashMaxWidth, dashMaxHeight);
    if (startSeconds > 0)
        backend_set_start(startSeconds);
    backend_set_playbin3(usePlaybin3);
    backend_set_audio_uri(audioUri);
    /* -i <n>, before the start: the n-th entry of a_l (as "ai<n>"); the
     * DASH pipeline takes the audio set when it is created, playbin switches
     * once the track list is known */
    if (audioTrackIdx >= 0)
        audioTrackSts = backend_set_track_at('a', audioTrackIdx);

    commandRetVal = backend_play(filename, downloadBufferPath, ringBufferMaxSize, bufferDuration, bufferSize, pHeaderFields, videoSinkName, audioSinkName, subtitlesEnabled);
    {
        g_autofree gchar *escapedFile = json_escape(argv[1]);
        fprintf(stderr, "{\"PLAYBACK_PLAY\":{\"file\":\"%s\", \"sts\":%d}}\n", escapedFile, commandRetVal);
    }
    if (0 == commandRetVal && audioTrackIdx >= 0)
    {
        /* same answer as for an "a<N>" command */
        fprintf(stderr, "{\"a_s\":{\"id\":%d,\"sts\":%d}}\n", audioTrackIdx, audioTrackSts);
    }

    if(0 == commandRetVal)
    {
        retCode = RunCommandLoop(argv[1]);
    }
    else
    {
        /* the pipeline could not be built (no playbin): 246, which E2iPlayer
         * reports as missing GStreamer plugins */
        g_autofree gchar *escapedFile = json_escape(argv[1]);
        fprintf(stderr, "{\"PLAYBACK_OPEN\":{\"OutputName\":\"gstreamer\", \"file\":\"%s\", \"sts\":%d}}\n", escapedFile, commandRetVal);
        retCode = GP2_EXIT_NO_PIPELINE;
    }

    if (0 != backend_deinit())
    {
        /* the pipeline did not stop: its threads still use the wake pipe */
        fflush(stdout);
        fflush(stderr);
        /* _exit skips LogStop: the pipe to the front end and the file */
        LogDrainPipe();
        LogRingWrite("gstplayer2: the last lines, the pipeline did not stop\n");
        _exit(GP2_EXIT_ERROR);
    }

    if(-1 < g_pfd[0])
    {
        close(g_pfd[0]);
    }
    if(-1 < g_pfd[1])
    {
        close(g_pfd[1]);
    }

    /* the strings and headers of the options stay: the backend still points
     * to them, the process ends here */
    exit(retCode);
}
