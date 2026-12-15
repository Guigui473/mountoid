/*
 * Mountoid — SPDX-License-Identifier: GPL-3.0-or-later
 *
 * fs.h — FUSE file system exposing a backend (MTP device) as a volume.
 */
#ifndef MOUNTOID_FS_H
#define MOUNTOID_FS_H

#include "backend.h"
#include <stdint.h>

typedef struct {
    backend    *bk;
    const char *mountpoint;
    const char *volname;
    const char *staging_dir;   /* local copies of files being written */
    const char *unsent_dir;    /* where failed uploads are rescued    */
    int         ttl;           /* directory refresh period (s)        */
    uint64_t    backlog_limit; /* bytes waiting for upload before throttling */
    const char *volicon;       /* .icns shown for the volume, or NULL  */
} fs_config;

/* Runs fuse_main(); returns when the volume is unmounted and every pending
 * upload has been sent (or rescued to unsent_dir). */
int fs_run(const fs_config *cfg, int argc, char **argv);

/* Statistics after fs_run() returned. */
typedef struct {
    uint64_t uploaded;
    uint64_t failed;
    int      device_gone;
    int      mounted;       /* the kernel/FSKit actually mounted the volume */
} fs_stats;
void fs_get_stats(fs_stats *out);

#endif
