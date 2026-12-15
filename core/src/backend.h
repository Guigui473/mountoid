/*
 * Mountoid — Android (MTP) devices as regular volumes on macOS.
 * Copyright (C) 2026 Mountoid contributors
 * SPDX-License-Identifier: GPL-3.0-or-later
 *
 * backend.h — abstraction of a device holding an MTP-like object tree.
 *
 * Two implementations exist:
 *   - backend_mtp.c  : real devices through libmtp
 *   - backend_mock.c : a local directory that mimics MTP semantics (tests)
 *
 * All calls are made by fs.c with the device lock held: implementations do
 * not need to be thread-safe. Every function returns 0 on success or a
 * negative errno value.
 */
#ifndef MOUNTOID_BACKEND_H
#define MOUNTOID_BACKEND_H

#include <stdint.h>
#include <stddef.h>
#include <time.h>

/* Parent handle meaning "root of the storage". */
#define BK_ROOT 0xFFFFFFFFu

typedef struct {
    uint32_t id;
    uint32_t storage;
    uint32_t parent;
    char    *name;      /* malloc'd, owned by the array */
    int      is_dir;
    uint64_t size;
    time_t   mtime;
} bk_entry;

typedef struct {
    uint32_t id;
    char    *description;   /* malloc'd */
    uint64_t capacity;
    uint64_t free_bytes;
    int      read_only;
} bk_storage;

typedef void (*bk_progress_fn)(uint64_t done, uint64_t total, void *ctx);

typedef struct backend backend;
struct backend {
    const char *kind;

    /* Device description (malloc'd strings, may be NULL). */
    char *display_name;
    char *serial;
    int   bus, dev;     /* USB location actually opened (may change on reset) */
    int   vendor_id, product_id;   /* USB identity, to find it again */

    /* Capabilities. */
    int has_partial_read;
    int can_move;

    /* Set by the implementation once the device is unreachable. */
    volatile int gone;

    /* Optional progress callback for slow folder listings (set by fs.c),
     * and how the last listing was obtained (1 = one request). */
    bk_progress_fn list_progress;
    void          *list_progress_ctx;
    int            last_list_fast;

    int  (*get_storages)(backend *b, bk_storage **out, int *n);
    int  (*list)(backend *b, uint32_t storage, uint32_t parent,
                 bk_entry **out, int *n);
    int  (*children)(backend *b, uint32_t storage, uint32_t parent,
                     uint32_t **ids, int *n);
    int  (*stat)(backend *b, uint32_t id, bk_entry *out);
    int  (*read)(backend *b, uint32_t id, uint64_t off, uint32_t len,
                 void *buf, uint32_t *got);
    int  (*download)(backend *b, uint32_t id, int fd);
    int  (*upload)(backend *b, int fd, uint64_t size, uint32_t storage,
                   uint32_t parent, const char *name, uint32_t *new_id,
                   bk_progress_fn progress, void *ctx);
    int  (*mkdir)(backend *b, uint32_t storage, uint32_t parent,
                  const char *name, uint32_t *new_id);
    int  (*remove)(backend *b, uint32_t id);
    int  (*rename)(backend *b, uint32_t id, const char *new_name);
    int  (*move)(backend *b, uint32_t id, uint32_t storage, uint32_t parent);
    void (*close)(backend *b);
    /* Optional: USB timeout in ms (0 = default). */
    void (*set_timeout)(backend *b, int ms);
    /* Optional (NULL if unsupported): write an existing object in place,
     * piece by piece (Android's edit-object extension). Used to send a
     * file to the phone while the Mac is still writing it. */
    int (*begin_edit)(backend *b, uint32_t id);
    int (*send_part)(backend *b, uint32_t id, uint64_t off, const void *buf, uint32_t len);
    int (*end_edit)(backend *b, uint32_t id);

    void *priv;
};

void bk_free_entries(bk_entry *e, int n);
void bk_free_storages(bk_storage *s, int n);

/* Constructors. */
backend *backend_mock_open(const char *root_dir);

typedef struct {
    int      bus;
    int      dev;
    uint16_t vendor_id;
    uint16_t product_id;
    char     vendor[128];
    char     product[128];
} bk_raw_device;

#ifdef HAVE_LIBMTP
int      backend_mtp_list(bk_raw_device **out, int *n);
/* Opens the MTP device at bus:dev (-1: any); with vid/pid >= 0, only that
 * model, followed to its new address if it re-enumerated; with a USB
 * serial number, only that very device. */
backend *backend_mtp_open(int bus, int dev, int vid, int pid, const char *serial,
                          int free_ptp, char *err, size_t errlen);
#endif

#endif
