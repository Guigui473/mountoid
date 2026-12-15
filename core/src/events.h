/*
 * Mountoid — SPDX-License-Identifier: GPL-3.0-or-later
 *
 * events.h — machine-readable status lines (JSON, one object per line)
 * sent to the menu bar app. libmtp prints chatter on stdout, so events go
 * to a private duplicate of the original stdout and fd 1 is pointed at
 * stderr (see events_init).
 */
#ifndef MOUNTOID_EVENTS_H
#define MOUNTOID_EVENTS_H

#include <stdint.h>

void events_init(void);

/* Emit {"event":"<name>", ...}. Fields are given as a NULL-terminated list
 * of (key, type, value) triples where type is 's' (const char*),
 * 'i' (long long) or 'b' (int, rendered true/false). */
void ev(const char *name, ...);

#define EV_S(k, v) (k), (int)'s', (const char *)(v)
#define EV_I(k, v) (k), (int)'i', (long long)(v)
#define EV_B(k, v) (k), (int)'b', (int)(v)
#define EV_END     (const char *)0

/* Human-readable line on stderr (the log file), prefixed with the local
 * time to the millisecond so it can be matched with macOS' own log. */
void logmsg(const char *fmt, ...) __attribute__((format(printf, 1, 2)));

/* Write a JSON-escaped string (with quotes) into buf. Returns length. */
int json_escape(char *buf, int cap, const char *s);

#endif
