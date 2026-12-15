/*
 * Mountoid — SPDX-License-Identifier: GPL-3.0-or-later
 */
#include "events.h"

#include <stdarg.h>
#include <sys/time.h>
#include <time.h>

#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

static int ev_fd = -1;
static pthread_mutex_t ev_lk = PTHREAD_MUTEX_INITIALIZER;

void events_init(void)
{
    fflush(stdout);
    ev_fd = dup(STDOUT_FILENO);
    /* Anything else that writes to stdout (libmtp) now goes to stderr. */
    dup2(STDERR_FILENO, STDOUT_FILENO);
}

int json_escape(char *buf, int cap, const char *s)
{
    int n = 0;
    if (cap < 3)
        return 0;
    buf[n++] = '"';
    for (const unsigned char *p = (const unsigned char *)(s ? s : ""); *p; p++) {
        if (n > cap - 8)
            break;
        switch (*p) {
        case '"':  buf[n++] = '\\'; buf[n++] = '"';  break;
        case '\\': buf[n++] = '\\'; buf[n++] = '\\'; break;
        case '\n': buf[n++] = '\\'; buf[n++] = 'n';  break;
        case '\r': buf[n++] = '\\'; buf[n++] = 'r';  break;
        case '\t': buf[n++] = '\\'; buf[n++] = 't';  break;
        default:
            if (*p < 0x20)
                n += snprintf(buf + n, cap - n, "\\u%04x", *p);
            else
                buf[n++] = (char)*p;
        }
    }
    buf[n++] = '"';
    buf[n] = 0;
    return n;
}

void ev(const char *name, ...)
{
    char line[8192];
    int n = 0;
    va_list ap;

    n += snprintf(line + n, sizeof(line) - n, "{\"event\":");
    n += json_escape(line + n, (int)sizeof(line) - n, name);

    va_start(ap, name);
    for (;;) {
        const char *key = va_arg(ap, const char *);
        if (!key)
            break;
        int type = va_arg(ap, int);
        if (n > (int)sizeof(line) - 64)
            break;
        line[n++] = ',';
        n += json_escape(line + n, (int)sizeof(line) - n, key);
        line[n++] = ':';
        if (type == 's') {
            const char *v = va_arg(ap, const char *);
            n += json_escape(line + n, (int)sizeof(line) - n, v);
        } else if (type == 'i') {
            long long v = va_arg(ap, long long);
            n += snprintf(line + n, sizeof(line) - n, "%lld", v);
        } else {
            int v = va_arg(ap, int);
            n += snprintf(line + n, sizeof(line) - n, "%s", v ? "true" : "false");
        }
    }
    va_end(ap);
    if (n > (int)sizeof(line) - 3)
        n = (int)sizeof(line) - 3;
    line[n++] = '}';
    line[n++] = '\n';

    pthread_mutex_lock(&ev_lk);
    int fd = ev_fd >= 0 ? ev_fd : STDOUT_FILENO;
    const char *p = line;
    while (n > 0) {
        ssize_t w = write(fd, p, (size_t)n);
        if (w <= 0)
            break;
        p += w;
        n -= (int)w;
    }
    pthread_mutex_unlock(&ev_lk);
}

void logmsg(const char *fmt, ...)
{
    struct timeval tv;
    struct tm tm;
    char ts[16], line[1024];
    gettimeofday(&tv, NULL);
    time_t t = tv.tv_sec;
    localtime_r(&t, &tm);
    strftime(ts, sizeof(ts), "%H:%M:%S", &tm);
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(line, sizeof(line), fmt, ap);
    va_end(ap);
    /* One write per line: threads do not interleave inside a line. */
    fprintf(stderr, "%s.%03d %s\n", ts, (int)(tv.tv_usec / 1000), line);
}
