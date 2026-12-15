/*
 * Mountoid — SPDX-License-Identifier: GPL-3.0-or-later
 *
 * fs.c — the FUSE file system.
 *
 * Design
 * ------
 * - The device tree is mirrored lazily in memory: a folder is listed the
 *   first time it is looked into, then refreshed in the background of
 *   readdir() (cheap "children handles" diff) at most every few seconds.
 * - Reads use MTP GetPartialObject with an adaptive read-ahead window, so
 *   Quick Look or a video player can seek without downloading the file.
 *   Devices without partial reads get a whole-file local copy instead.
 * - Writes go to a local staging file. When the last handle is closed the
 *   file joins an upload queue served by one worker thread (write-back,
 *   like the cache of a USB stick: eject waits for the queue). MTP cannot
 *   overwrite an object, so a modified file is sent under a temporary
 *   name, the old object deleted, then the new one renamed.
 * - libmtp is not thread-safe: every backend call holds `dev`. The tree
 *   has its own lock `tree` so Finder stays responsive while a long upload
 *   is running. Lock order is always dev -> tree.
 * - Finder litter (.DS_Store, ._*) and extended attributes live in memory
 *   only and never reach the phone. A virtual .metadata_never_index keeps
 *   Spotlight from crawling the whole phone.
 */
#define _GNU_SOURCE
#define FUSE_USE_VERSION 31
#ifdef __APPLE__
/* Use the portable (Linux-identical) libfuse3 signatures on macFUSE. */
#define FUSE_DARWIN_ENABLE_EXTENSIONS 0
#endif
#include <fuse.h>

#include "fs.h"
#include "events.h"
#include "unorm.h"

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>
#include <sys/xattr.h>

#ifndef ENOATTR
#define ENOATTR ENODATA
#endif
#ifndef RENAME_NOREPLACE
#define RENAME_NOREPLACE (1 << 0)
#endif
#ifndef RENAME_EXCHANGE
#define RENAME_EXCHANGE (1 << 1)
#endif
#ifndef XATTR_CREATE
#define XATTR_CREATE 1
#endif
#ifndef XATTR_REPLACE
#define XATTR_REPLACE 2
#endif

#ifdef __APPLE__
#define EUNLINKDIR EPERM
#else
#define EUNLINKDIR EISDIR
#endif

/* First read of a file: small, Finder often wants only the beginning
 * (thumbnails, previews: every photo of a Camera folder). The window
 * doubles while reading goes on; from RA_PREFETCH the next window is
 * fetched in the background. */
#define RA_MIN      (128u * 1024u)
#define RA_PREFETCH (2u * 1024u * 1024u)
#define RA_MAX      (8u * 1024u * 1024u)
#define HASH_BITS   17
#define HASH_SIZE   (1u << HASH_BITS)
#define XATTR_MAX_VALUE   (256u * 1024u)
#define XATTR_MAX_TOTAL   (16u * 1024u * 1024u)

/* ------------------------------------------------------------------ */
/* Data structures                                                     */

enum { ST_IDLE = 0, ST_QUEUED, ST_UPLOADING };

typedef struct xattr_s {
    struct xattr_s *next;
    char  *name;
    size_t len;
    char  *val;
} xattr_t;

typedef struct node node;
struct node {
    node     *parent;
    node     *child, *next, *prev;     /* children list (siblings)      */
    node     *hn;                      /* chain in the (parent,name) hash */
    node     *hi;                      /* chain in the id hash           */
    node     *qnext;                   /* upload queue                   */
    char     *name;
    uint32_t  id;                      /* MTP handle, 0 = local only     */
    uint32_t  storage;
    unsigned  is_dir : 1, is_storage : 1, is_vroot : 1, virt : 1, ghost : 1,
              listed : 1, in_tree : 1, in_ih : 1, deleted : 1, failed : 1,
              fsync_req : 1, staging_busy : 1, mark : 1;
    int       state;
    uint64_t  size;
    uint64_t  qsize;
    time_t    mtime;
    double    listed_at, list_cost;
    unsigned  gen;
    int       open_count;
    int       refs;
    size_t    nchildren;
    int       sfd;                     /* staging file descriptor        */
    char     *spath;
    /* Live upload: a new file written from start to end, in order (a copy
     * in the Finder), goes to the phone while it is being written, under a
     * temporary name, renamed when complete. The staging file stays the
     * reference: anything unusual and the regular upload takes over. */
    int       live;                    /* still possible for this file   */
    int       live_busy;               /* a piece is being sent          */
    uint32_t  live_id;                 /* temporary object on the phone  */
    int       werr;                    /* write refused (phone full…): the
                                          file is given up, nothing sent  */
    int       fail_err;                /* last upload error (-errno)     */
    uint64_t  live_sent;               /* bytes already on the phone     */
    uint64_t *live_iv;                 /* ranges written so far, sorted:
                                          start, end, start, end…        */
    int       live_niv, live_ivcap;    /* number of ranges, capacity     */
    uint64_t  live_rewrites;           /* bytes written again after being
                                          sent (sent again)              */
    int       dirty;
    unsigned  wgen;                    /* bumped on every modification   */
    uint64_t  ino;                     /* stable inode number (Finder/FSKit use it as file id) */
    xattr_t  *xa;
};

typedef struct {
    node           *n;
    pthread_mutex_t lk;
    char           *ra;
    uint32_t        ra_cap, ra_len, ra_win;
    uint64_t        ra_off;
    /* Prefetch: while the Mac consumes the current window, the next one
     * is already coming over USB (the link never idles during a copy). */
    pthread_cond_t  pf_cv;
    pthread_t       pf_thread;
    int             pf_state;          /* PF_NONE / PF_RUNNING / PF_DONE */
    int             pf_err;
    char           *pf;
    uint32_t        pf_cap, pf_len;
    uint64_t        pf_off;
    uint32_t        pf_id;
    /* Throughput, for the log. */
    uint64_t        rd_bytes;
    double          rd_start;
} fhandle;

enum { PF_NONE, PF_RUNNING, PF_DONE };

static struct {
    uint64_t read_total;      /* bytes read from the phone since mount (dev lock) */
    uint64_t sent_total;      /* bytes sent to the phone since mount (dev lock) */
    pthread_mutex_t prog_lk;  /* rate limit of read_progress events */
    double   prog_last;
    uint64_t link_bytes;      /* read from the phone since link_t0 (dev lock) */
    double   link_t0;
    char   *icon_data;       /* volume icon (.VolumeIcon.icns), or NULL */
    size_t  icon_size;
    node   *icon_node;
    fs_config        cfg;
    backend         *bk;
    pthread_mutex_t  dev;
    pthread_mutex_t  tree;
    pthread_cond_t   cv;
    node            *root;
    node           **nh;
    node           **ih;
    bk_storage      *st;
    int              nst;
    double           st_at;
    node            *qhead, *qtail;
    int              qcount;
    uint64_t         qbytes;
    pthread_t        worker;
    int              worker_started;
    int              stopping;
    uint64_t         uploaded, failed;
    size_t           xattr_total;
    uid_t            uid;
    gid_t            gid;
    time_t           mount_time;
    struct fuse     *fuse;
    unsigned long    seq;
    uint64_t         next_local_ino;
    int              gone_reported;
} G;

static volatile sig_atomic_t refresh_gen = 1;

/* ------------------------------------------------------------------ */
/* Small helpers                                                       */

static double now_s(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + ts.tv_nsec / 1e9;
}

static void lock_tree(void)   { pthread_mutex_lock(&G.tree); }
static void unlock_tree(void) { pthread_mutex_unlock(&G.tree); }
static void lock_dev(void)    { pthread_mutex_lock(&G.dev); }
static void unlock_dev(void)  { pthread_mutex_unlock(&G.dev); }

/* Must be called with dev held, right after a backend call. */
static void check_gone(void)
{
    if (G.bk->gone && !G.gone_reported) {
        G.gone_reported = 1;
        logmsg("the phone stopped answering: unmounting");
        ev("device_gone", EV_END);
        if (G.fuse) {
            fuse_exit(G.fuse);
            /* FUSE threads sleep in read(/dev/fuse): libfuse's own
             * SIGTERM handler wakes the loop up and unmounts. */
            kill(getpid(), SIGTERM);
        }
    }
}

static int is_ghost_name(const char *name)
{
    return strcmp(name, ".DS_Store") == 0 ||
           strncmp(name, "._", 2) == 0 ||
           strcmp(name, ".apdisk") == 0 ||
           strcmp(name, "Icon\r") == 0;
}

/* Folders macOS likes to create on every volume. Refusing them is the
 * documented way to say "this volume has no trash / no index". */
static int is_forbidden_dir(const char *name)
{
    static const char *const names[] = {
        ".Trashes", ".Trash", ".fseventsd", ".Spotlight-V100",
        ".TemporaryItems", ".DocumentRevisions-V100", ".VolumeIcon.icns", NULL
    };
    for (int i = 0; names[i]; i++)
        if (strcmp(name, names[i]) == 0)
            return 1;
    return 0;
}

/* Names are kept precomposed (NFC), as Android writes them: names typed
 * or copied on the Mac arrive decomposed (NFD). */
static char *sanitize_name(const char *in)
{
    char *s = un_nfc(in && *in ? in : "_");
    for (char *p = s; *p; p++)
        if (*p == '/')
            *p = '_';
    return s;
}

/* ------------------------------------------------------------------ */
/* Hash tables                                                         */

static uint32_t hash_name(const node *parent, const char *name, size_t len)
{
    uint64_t h = 1469598103934665603ull;
    uintptr_t p = (uintptr_t)parent;
    for (size_t i = 0; i < sizeof(p); i++) {
        h ^= (p >> (i * 8)) & 0xff;
        h *= 1099511628211ull;
    }
    h = un_hash(h, name, len);      /* "é" and "e" + U+0301: same bucket */
    return (uint32_t)(h ^ (h >> 32)) & (HASH_SIZE - 1);
}

static uint32_t hash_id(uint32_t id)
{
    return (id * 2654435761u) >> (32 - HASH_BITS);
}

static node *nh_find(const node *parent, const char *name, size_t len)
{
    for (node *n = G.nh[hash_name(parent, name, len)]; n; n = n->hn)
        if (n->parent == parent && un_equal(n->name, strlen(n->name), name, len))
            return n;
    return NULL;
}

static void nh_insert(node *n)
{
    uint32_t h = hash_name(n->parent, n->name, strlen(n->name));
    n->hn = G.nh[h];
    G.nh[h] = n;
}

static void nh_remove(node *n)
{
    uint32_t h = hash_name(n->parent, n->name, strlen(n->name));
    for (node **pp = &G.nh[h]; *pp; pp = &(*pp)->hn) {
        if (*pp == n) {
            *pp = n->hn;
            n->hn = NULL;
            return;
        }
    }
}

static node *ih_find(uint32_t id)
{
    for (node *n = G.ih[hash_id(id)]; n; n = n->hi)
        if (n->id == id)
            return n;
    return NULL;
}

static void ih_insert(node *n)
{
    if (n->id == 0 || n->id == BK_ROOT || n->in_ih)
        return;
    uint32_t h = hash_id(n->id);
    n->hi = G.ih[h];
    G.ih[h] = n;
    n->in_ih = 1;
}

static void ih_remove(node *n)
{
    if (!n->in_ih)
        return;
    uint32_t h = hash_id(n->id);
    for (node **pp = &G.ih[h]; *pp; pp = &(*pp)->hi) {
        if (*pp == n) {
            *pp = n->hi;
            n->hi = NULL;
            break;
        }
    }
    n->in_ih = 0;
}

/* ------------------------------------------------------------------ */
/* Nodes (tree lock held)                                              */

#define INO_ROOT    1ull
#define INO_ICON    14ull                /* /.VolumeIcon.icns       */
#define INO_VIRTUAL 15ull
#define INO_STORAGE 16ull                 /* + storage index        */
#define INO_DEVICE  0x100000000ull        /* + MTP object handle    */
#define INO_LOCAL   0x200000000ull        /* + counter (new files)  */

static node *node_new(const char *name)
{
    node *n = calloc(1, sizeof(*n));
    n->name = sanitize_name(name);
    n->ino = INO_LOCAL + __sync_add_and_fetch(&G.next_local_ino, 1);
    n->sfd = -1;
    n->mtime = time(NULL);
    return n;
}

static void drop_staging(node *n)
{
    if (n->sfd >= 0)
        close(n->sfd);
    n->sfd = -1;
    if (n->spath) {
        unlink(n->spath);
        free(n->spath);
        n->spath = NULL;
    }
}

static void node_free(node *n)
{
    drop_staging(n);
    free(n->live_iv);
    for (xattr_t *x = n->xa, *nx; x; x = nx) {
        nx = x->next;
        G.xattr_total -= x->len;
        free(x->name);
        free(x->val);
        free(x);
    }
    free(n->name);
    free(n);
}

static void maybe_free(node *n)
{
    if (!n->in_tree && n->refs == 0 && n->state == ST_IDLE && !n->staging_busy &&
        n->child == NULL && n != G.root)
        node_free(n);
}

static void ref(node *n) { n->refs++; }

static void unref_locked(node *n)
{
    n->refs--;
    maybe_free(n);
}

static void put(node *n)
{
    if (!n)
        return;
    lock_tree();
    unref_locked(n);
    unlock_tree();
}

/* Link n under parent. */
static void attach(node *parent, node *n)
{
    n->parent = parent;
    n->prev = NULL;
    n->next = parent->child;
    if (parent->child)
        parent->child->prev = n;
    parent->child = n;
    parent->nchildren++;
    nh_insert(n);
    ih_insert(n);
    n->in_tree = 1;
}

/* Unlink n from its parent, keeping its own subtree intact. */
static void detach(node *n)
{
    node *p = n->parent;
    if (!p)
        return;
    nh_remove(n);
    if (n->prev)
        n->prev->next = n->next;
    else
        p->child = n->next;
    if (n->next)
        n->next->prev = n->prev;
    n->next = n->prev = NULL;
    p->nchildren--;
    n->parent = NULL;
}

static void dequeue(node *n)
{
    if (n->state != ST_QUEUED)
        return;
    node **pp = &G.qhead;
    node *prev = NULL;
    for (; *pp; prev = *pp, pp = &(*pp)->qnext) {
        if (*pp == n) {
            *pp = n->qnext;
            if (G.qtail == n)
                G.qtail = prev;
            n->qnext = NULL;
            break;
        }
    }
    G.qcount--;
    G.qbytes -= n->qsize;
    n->state = ST_IDLE;
    pthread_cond_broadcast(&G.cv);
    unref_locked(n);  /* queue reference; caller still holds its own */
}

static void enqueue(node *n)
{
    if (n->state != ST_IDLE || n->ghost || !n->in_tree)
        return;
    n->state = ST_QUEUED;
    n->qsize = n->size;
    n->qnext = NULL;
    if (G.qtail)
        G.qtail->qnext = n;
    else
        G.qhead = n;
    G.qtail = n;
    G.qcount++;
    G.qbytes += n->qsize;
    ref(n);
    pthread_cond_broadcast(&G.cv);
}

static int subtree_busy(node *n)
{
    if (n->dirty || n->state != ST_IDLE || n->open_count > 0 || n->staging_busy)
        return 1;
    for (node *c = n->child; c; c = c->next)
        if (subtree_busy(c))
            return 1;
    return 0;
}

/* Remove n (and its subtree) from the tree. */
static void remove_node(node *n)
{
    while (n->child) {
        node *c = n->child;
        remove_node(c);
    }
    if (n->state == ST_QUEUED)
        dequeue(n);
    detach(n);
    ih_remove(n);
    n->in_tree = 0;
    n->deleted = 1;
    maybe_free(n);
}

/* Move/rename n inside the tree. */
static void relink(node *n, node *newparent, const char *newname)
{
    char *nm = sanitize_name(newname);   /* newname may be n->name */
    detach(n);
    free(n->name);
    n->name = nm;
    attach(newparent, n);
}

static int make_staging_file(int *fd_out, char **path_out)
{
    char *p = NULL;
    unsigned long seq = __sync_add_and_fetch(&G.seq, 1);
    if (asprintf(&p, "%s/s%lu", G.cfg.staging_dir, seq) < 0)
        return -ENOMEM;
    int fd = open(p, O_RDWR | O_CREAT | O_EXCL | O_TRUNC, 0600);
    if (fd < 0) {
        int e = errno;
        free(p);
        return -e;
    }
    *fd_out = fd;
    *path_out = p;
    return 0;
}

static void fill_stat(const node *n, struct stat *st)
{
    memset(st, 0, sizeof(*st));
    if (n->is_dir) {
        st->st_mode = S_IFDIR | 0755;
        st->st_nlink = 2;
    } else {
        st->st_mode = S_IFREG | (n->virt ? 0444 : 0644);
        st->st_nlink = 1;
        st->st_size = (off_t)n->size;
        st->st_blocks = (blkcnt_t)((n->size + 511) / 512);
    }
    st->st_uid = G.uid;
    st->st_gid = G.gid;
    st->st_blksize = 65536;
    st->st_ino = (ino_t)n->ino;
    time_t t = n->mtime ? n->mtime : G.mount_time;
    st->st_mtime = t;
    st->st_ctime = t;
    st->st_atime = t;
#ifdef __APPLE__
    st->st_birthtimespec.tv_sec = t;
#endif
}

/* ------------------------------------------------------------------ */
/* Directory listing                                                   */

static double dir_ttl(const node *d)
{
    double t = 4.0 * d->list_cost;
    return t > G.cfg.ttl ? t : G.cfg.ttl;
}

/* Merge a listing into d (tree lock held). Entries with name == NULL are
 * already-known handles (incremental refresh). */
static void merge(node *d, bk_entry *ents, int n)
{
    for (node *c = d->child; c; c = c->next)
        c->mark = 0;

    for (int i = 0; i < n; i++) {
        bk_entry *e = &ents[i];
        node *c = ih_find(e->id);
        if (c) {
            if (!e->name) {
                if (c->parent == d)
                    c->mark = 1;
                continue;
            }
            int idle = c->state == ST_IDLE && !c->dirty && c->open_count == 0;
            if (c->parent != d) {
                if (!idle || !c->in_tree || nh_find(d, e->name, strlen(e->name)))
                    continue;
                relink(c, d, e->name);            /* moved on the phone */
            } else if (!un_equal(c->name, strlen(c->name), e->name, strlen(e->name)) && idle &&
                       !nh_find(d, e->name, strlen(e->name))) {
                relink(c, d, e->name);            /* renamed on the phone */
            }
            if (idle && c->sfd < 0) {
                c->size = e->size;
                c->mtime = e->mtime;
            }
            c->mark = 1;
            continue;
        }
        if (!e->name || !*e->name || !strcmp(e->name, ".") || !strcmp(e->name, ".."))
            continue;
        if (!strncmp(e->name, ".mountoid-", 10))
            continue;                     /* a file being sent (temporary name) */
        char *nm = sanitize_name(e->name);
        node *clash = nh_find(d, nm, strlen(nm));
        if (clash) {
            /* A local (not yet uploaded) node or a duplicate name. */
            clash->mark = 1;
            free(nm);
            continue;
        }
        c = node_new(nm);
        free(nm);
        c->id = e->id;
        c->ino = INO_DEVICE + e->id;
        c->storage = d->storage;
        c->is_dir = e->is_dir ? 1 : 0;
        c->size = e->size;
        c->mtime = e->mtime;
        attach(d, c);
        c->mark = 1;
    }

    for (node *c = d->child, *next; c; c = next) {
        next = c->next;
        if (c->mark || c->id == 0 || c->virt || c->is_storage)
            continue;
        if (subtree_busy(c))
            continue;
        remove_node(c);
    }
}

/* Progress of a slow folder listing (only one at a time: dev is held). */
static struct {
    char   name[256];
    double t0, last;
    int    announced;
} LP;

static void list_progress_cb(uint64_t done, uint64_t total, void *ctx)
{
    (void)ctx;
    double t = now_s();
    if (t - LP.t0 < 1.5 && done < total)
        return;                         /* quick listings stay silent */
    if (done < total && t - LP.last < 0.5)
        return;
    LP.last = t;
    LP.announced = 1;
    ev("listing", EV_S("name", LP.name), EV_I("done", done), EV_I("total", total), EV_END);
}

/* List or refresh directory d from the device. Called without locks. */
static int dir_load(node *d, int force_full, int wait_for_device)
{
    if (wait_for_device) {
        lock_dev();
    } else if (pthread_mutex_trylock(&G.dev) != 0) {
        return 0;   /* device busy (upload): keep serving the cache */
    }
    if (G.bk->gone) {
        unlock_dev();
        return -ENXIO;
    }
    lock_tree();
    if (d->is_vroot || (!d->in_tree && d != G.root) ||
        (!d->is_storage && d->id == 0)) {
        d->listed = 1;
        d->listed_at = now_s();
        d->gen = (unsigned)refresh_gen;
        unlock_tree();
        unlock_dev();
        return d->in_tree || d == G.root ? 0 : -ENOENT;
    }
    int full = force_full || !d->listed || d->gen != (unsigned)refresh_gen;
    uint32_t storage = d->storage;
    uint32_t parent = d->is_storage ? BK_ROOT : d->id;
    snprintf(LP.name, sizeof(LP.name), "%s",
             d == G.root && G.cfg.volname ? G.cfg.volname : d->name);
    ref(d);
    unlock_tree();

    double t0 = now_s();
    bk_entry *ents = NULL;
    int n = 0, r;
    if (full) {
        LP.t0 = LP.last = t0;
        LP.announced = 0;
        G.bk->list_progress = list_progress_cb;
        r = G.bk->list(G.bk, storage, parent, &ents, &n);
        G.bk->list_progress = NULL;
        double dt = now_s() - t0;
        if (LP.announced)
            ev("listing_done", EV_S("name", LP.name), EV_I("count", n), EV_END);
        if (dt > 1.0 || getenv("MOUNTOID_DEBUG"))
            logmsg("list \"%s\": %d entries in %.1f s (%s)%s", LP.name, n, dt,
                   G.bk->last_list_fast ? "whole folder at once" : "one request per file",
                   r < 0 ? " FAILED" : "");
    } else {
        uint32_t *ids = NULL;
        int k = 0;
        r = G.bk->children(G.bk, storage, parent, &ids, &k);
        if (r == 0) {
            ents = calloc((size_t)(k ? k : 1), sizeof(bk_entry));
            int m = 0;
            for (int i = 0; i < k; i++) {
                lock_tree();
                node *c = ih_find(ids[i]);
                int known = c && c->parent == d;
                unlock_tree();
                if (known) {
                    ents[m].id = ids[i];
                    ents[m].name = NULL;
                    m++;
                } else if (G.bk->stat(G.bk, ids[i], &ents[m]) == 0) {
                    m++;
                } else if (G.bk->gone) {
                    r = -ENXIO;
                    break;
                }
            }
            n = m;
        }
        free(ids);
    }
    check_gone();
    lock_tree();
    if (r == 0) {
        merge(d, ents, n);
        d->listed = 1;
        d->listed_at = now_s();
        d->list_cost = d->listed_at - t0;
        d->gen = (unsigned)refresh_gen;
    }
    unref_locked(d);
    unlock_tree();
    if (r == 0 && full) {
        /* Pieces of a send interrupted by an unplug or a crash. */
        char mine[40];
        int ml = snprintf(mine, sizeof(mine), ".mountoid-%ld-", (long)getpid());
        for (int i = 0; i < n && !G.bk->gone; i++) {
            const char *nm = ents[i].name;
            if (!nm || strncmp(nm, ".mountoid-", 10) || !strncmp(nm, mine, (size_t)ml))
                continue;
            if (G.bk->remove(G.bk, ents[i].id) == 0)
                logmsg("removed \"%s\" (left by an interrupted send)", nm);
        }
        check_gone();
    }
    unlock_dev();
    bk_free_entries(ents, n);
    return r;
}

/* ------------------------------------------------------------------ */
/* Path resolution                                                     */

/* Resolve path to a node (ref'd). Lists folders on the way as needed. */
static int lookup(const char *path, node **out)
{
    if (!path)
        return -ENOENT;
    node *refreshed = NULL;   /* folder already refreshed for a miss */
    for (int attempt = 0; attempt < 128; attempt++) {
        lock_tree();
        node *cur = G.root;
        const char *p = path;
        node *need = NULL;
        int wait = 1;
        int err = 0;
        for (;;) {
            while (*p == '/')
                p++;
            if (!*p)
                break;
            const char *q = strchr(p, '/');
            size_t len = q ? (size_t)(q - p) : strlen(p);
            if (!cur->is_dir) {
                err = -ENOTDIR;
                break;
            }
            if (!cur->listed) {
                need = cur;
                break;
            }
            node *c = nh_find(cur, p, len);
            if (!c) {
                /* Maybe created on the phone since the last listing:
                 * refresh once if the folder is stale (never for Finder
                 * litter, which can only exist locally). */
                char comp[256];
                snprintf(comp, sizeof(comp), "%.*s", (int)(len < 255 ? len : 255), p);
                if (cur != refreshed && !cur->is_vroot && !is_ghost_name(comp) &&
                    now_s() - cur->listed_at > dir_ttl(cur)) {
                    need = cur;
                    wait = 0;
                    break;
                }
                err = -ENOENT;
                break;
            }
            cur = c;
            p += len;
        }
        if (!need) {
            if (!err) {
                ref(cur);
                *out = cur;
            }
            unlock_tree();
            return err;
        }
        ref(need);
        unlock_tree();
        int r = dir_load(need, 0, wait);
        if (!wait)
            refreshed = need;     /* pointer only compared, never used */
        put(need);
        if (r < 0)
            return r == -ENXIO ? -EIO : r;
    }
    return -EIO;
}

/* Split "/a/b/c" into the parent node (ref'd) and the last component. */
static int lookup_parent(const char *path, node **parent, const char **name)
{
    const char *slash = strrchr(path, '/');
    if (!slash || !slash[1])
        return -EINVAL;
    *name = slash + 1;
    if (strlen(*name) > 255)
        return -ENAMETOOLONG;
    char *dir = strndup(path, (size_t)(slash - path));
    int r = lookup(*dir ? dir : "/", parent);
    free(dir);
    if (r == 0 && !(*parent)->is_dir) {
        put(*parent);
        return -ENOTDIR;
    }
    return r;
}

static node *node_from(const char *path, struct fuse_file_info *fi, int *err)
{
    node *n = NULL;
    if (fi && fi->fh) {
        n = ((fhandle *)(uintptr_t)fi->fh)->n;
        lock_tree();
        ref(n);
        unlock_tree();
        *err = 0;
        return n;
    }
    *err = lookup(path, &n);
    return *err ? NULL : n;
}

/* ------------------------------------------------------------------ */
/* Staging (local copy of a file being written)                        */

/* Make sure n has a local copy. for_write cancels a pending upload. With
 * empty=1 the current content is not downloaded (truncate to 0). */
static int stage(node *n, int for_write, int empty)
{
    lock_tree();
    for (;;) {
        while (n->state == ST_UPLOADING || n->staging_busy)
            pthread_cond_wait(&G.cv, &G.tree);
        if (for_write && n->state == ST_QUEUED)
            dequeue(n);
        if (n->sfd >= 0) {
            unlock_tree();
            return 0;
        }
        break;
    }
    n->staging_busy = 1;
    uint32_t id = n->id;
    uint64_t size = n->size;
    unlock_tree();

    int fd = -1;
    char *path = NULL;
    int r = make_staging_file(&fd, &path);
    if (r == 0 && id != 0 && size > 0 && !empty) {
        lock_dev();
        r = G.bk->download(G.bk, id, fd);
        check_gone();
        unlock_dev();
    }

    lock_tree();
    n->staging_busy = 0;
    if (r == 0) {
        n->sfd = fd;
        n->spath = path;
        if (empty)
            n->size = 0;
    } else {
        if (fd >= 0)
            close(fd);
        if (path) {
            unlink(path);
            free(path);
        }
    }
    pthread_cond_broadcast(&G.cv);
    unlock_tree();
    return r;
}

static void mark_modified(node *n, uint64_t new_size)
{
    n->size = new_size;
    n->mtime = time(NULL);
    n->dirty = 1;
    n->wgen++;
}

/* ------------------------------------------------------------------ */
/* Upload worker                                                       */

typedef struct {
    const char *name;
    double      last;
    uint64_t    base;        /* G.sent_total when this file started */
} upload_ctx;

/* Called from the upload (device lock held). "bytes" is everything sent
 * since mount: the app turns it into a rate. */
static void upload_progress(uint64_t done, uint64_t total, void *vctx)
{
    upload_ctx *c = vctx;
    G.sent_total = c->base + done;
    double t = now_s();
    if (t - c->last < 0.5 && done < total)
        return;
    c->last = t;
    ev("upload_progress", EV_S("name", c->name), EV_I("done", done),
       EV_I("total", total), EV_I("bytes", G.sent_total), EV_END);
}

/* Upload with replace semantics (dev held). */
static int do_upload(int fd, uint64_t size, uint32_t storage, uint32_t parent,
                     const char *name, uint32_t old_id, uint32_t *new_id)
{
    upload_ctx ctx = { name, 0, G.sent_total };
    backend *b = G.bk;
    if (old_id == 0)
        return b->upload(b, fd, size, storage, parent, name, new_id,
                         upload_progress, &ctx);

    char tmp[300];
    snprintf(tmp, sizeof(tmp), ".mountoid-%ld-%lu~%.200s", (long)getpid(),
             __sync_add_and_fetch(&G.seq, 1), name);
    uint32_t tmp_id = 0;
    int r = b->upload(b, fd, size, storage, parent, tmp, &tmp_id,
                      upload_progress, &ctx);
    if (r < 0)
        return r;
    r = b->remove(b, old_id);
    if (r < 0 && r != -ENOENT) {
        b->remove(b, tmp_id);
        return r;
    }
    if (b->rename(b, tmp_id, name) == 0) {
        *new_id = tmp_id;
        return 0;
    }
    if (b->gone)
        return -ENXIO;
    /* Renaming is not supported: send again under the final name. */
    r = b->upload(b, fd, size, storage, parent, name, new_id,
                  upload_progress, &ctx);
    if (r == 0)
        b->remove(b, tmp_id);
    return r;
}

static void live_drop_locked(node *n, const char *why);

static int copy_file(const char *from, const char *to)
{
    int in = open(from, O_RDONLY);
    if (in < 0)
        return -errno;
    int out = open(to, O_WRONLY | O_CREAT | O_EXCL, 0644);
    if (out < 0) {
        int e = errno;
        close(in);
        return -e;
    }
    char buf[1 << 16];
    ssize_t k;
    int r = 0;
    while ((k = read(in, buf, sizeof(buf))) > 0) {
        for (ssize_t w = 0; w < k;) {
            ssize_t x = write(out, buf + w, (size_t)(k - w));
            if (x < 0) {
                r = -errno;
                goto done;
            }
            w += x;
        }
    }
    if (k < 0)
        r = -errno;
done:
    close(in);
    close(out);
    return r;
}

static int mkdir_p(const char *path)
{
    char *p = strdup(path);
    for (char *s = p + 1; *s; s++) {
        if (*s == '/') {
            *s = 0;
            mkdir(p, 0755);
            *s = '/';
        }
    }
    int r = mkdir(p, 0755) == 0 || errno == EEXIST ? 0 : -errno;
    free(p);
    return r;
}

/* Keep a copy of a file that could not be sent (tree lock held). */
/* Short reason for the app's message. */
static const char *fail_reason(int err)
{
    switch (err) {
    case -ENOSPC: return "full";
    case -ENXIO:  return "unplugged";
    case -EACCES: return "denied";
    case -ENOENT: return "folder_gone";
    default:      return "error";
    }
}

/* What the writing application (the Finder) gets back. */
static int writer_err(int err)
{
    return err == -ENOSPC || err == -EACCES ? err : -EIO;
}

/* A file could not be sent. If the application that wrote it is still
 * waiting (close or fsync), it gets the error: the Finder reports it and
 * the original stays where it was on the Mac. Otherwise (nobody left to
 * tell) the data is kept in the Unsent folder so that nothing is lost. */
static void rescue(node *n, int err)
{
    char saved[PATH_MAX] = "";
    int told = n->fsync_req;
    n->fail_err = err;
    if (!told && n->spath && G.cfg.unsent_dir && mkdir_p(G.cfg.unsent_dir) == 0) {
        time_t t = time(NULL);
        struct tm tm;
        localtime_r(&t, &tm);
        char stamp[32];
        strftime(stamp, sizeof(stamp), "%Y%m%d-%H%M%S", &tm);
        snprintf(saved, sizeof(saved), "%s/%s %s", G.cfg.unsent_dir, stamp, n->name);
        if (link(n->spath, saved) != 0 && copy_file(n->spath, saved) != 0)
            saved[0] = 0;
    }
    G.failed++;
    logmsg("NOT sent \"%s\": %s (%s)", n->name, strerror(-err),
           told ? "copy reported as failed, the original stays on the Mac"
                : *saved ? "a copy is kept in Unsent" : "could not keep a copy");
    ev("upload_failed", EV_S("name", n->name), EV_S("error", strerror(-err)),
       EV_S("reason", fail_reason(err)), EV_I("reported", told),
       EV_S("saved_to", saved), EV_END);
}

static void *worker_main(void *arg)
{
    (void)arg;
    lock_tree();
    for (;;) {
        while (!G.qhead && !G.stopping)
            pthread_cond_wait(&G.cv, &G.tree);
        node *n = G.qhead;
        if (!n)
            break;
        G.qhead = n->qnext;
        if (!G.qhead)
            G.qtail = NULL;
        n->qnext = NULL;
        G.qcount--;
        G.qbytes -= n->qsize;

        if (!n->in_tree || n->deleted || n->ghost || !n->dirty || n->sfd < 0 ||
            (n->open_count > 0 && !n->fsync_req)) {
            /* Nothing to send, or still open: release() re-queues it. */
            n->state = ST_IDLE;
            n->fsync_req = 0;
            pthread_cond_broadcast(&G.cv);
            unref_locked(n);
            continue;
        }
        node *p = n->parent;
        if (G.bk->gone || !p || (!p->is_storage && p->id == 0)) {
            rescue(n, G.bk->gone ? -ENXIO : -ENOENT);
            n->failed = 1;
            n->state = ST_IDLE;
            n->fsync_req = 0;
            if (n->id == 0)
                remove_node(n);
            pthread_cond_broadcast(&G.cv);
            unref_locked(n);
            continue;
        }

        live_drop_locked(n, "sent the regular way");
        n->state = ST_UPLOADING;
        ref(p);
        char *name = strdup(n->name);
        char *spath = strdup(n->spath);
        uint32_t storage = p->storage;
        uint32_t parent = p->is_storage ? BK_ROOT : p->id;
        uint32_t old_id = n->id;
        unsigned wgen = n->wgen;
        int remaining = G.qcount;
        uint64_t remaining_bytes = G.qbytes;
        unlock_tree();

        int r;
        uint32_t new_id = 0;
        int fd = open(spath, O_RDONLY);
        struct stat st;
        double t_up = now_s();
        st.st_size = 0;
        if (fd < 0 || fstat(fd, &st) != 0) {
            r = -errno;
        } else {
            lock_dev();
            t_up = now_s();
            ev("upload_start", EV_S("name", name), EV_I("size", st.st_size),
               EV_I("queued_files", remaining), EV_I("queued_bytes", remaining_bytes),
               EV_END);
            r = do_upload(fd, (uint64_t)st.st_size, storage, parent, name, old_id, &new_id);
            check_gone();
            unlock_dev();
        }
        if (fd >= 0)
            close(fd);

        lock_tree();
        if (r == 0) {
            ih_remove(n);
            n->id = new_id;
            n->storage = storage;
            if (n->in_tree)
                ih_insert(n);
            n->dirty = n->wgen != wgen;
            n->failed = 0;
            G.uploaded++;
            if (n->open_count == 0 && !n->dirty)
                drop_staging(n);
            ev("upload_done", EV_S("name", name), EV_I("queued_files", G.qcount),
               EV_I("queued_bytes", G.qbytes), EV_END);
            /* Written files reach the phone in the background: the log
             * says when each one really is there. */
            double dt = now_s() - t_up;
            logmsg("sent \"%s\": %.1f MB in %.1f s (%.1f MB/s), %d file(s) still to send",
                   name, st.st_size / 1e6, dt, dt > 0 ? st.st_size / 1e6 / dt : 0.0, (int)G.qcount);
        } else {
            rescue(n, r);
            n->failed = 1;
            n->dirty = 0;
            if (old_id == 0) {
                if (n->in_tree)
                    remove_node(n);
            } else if (p->in_tree || p == G.root) {
                p->gen = 0;             /* force a full relist of the folder */
                if (n->open_count == 0)
                    drop_staging(n);
            }
        }
        n->state = ST_IDLE;
        n->fsync_req = 0;
        pthread_cond_broadcast(&G.cv);
        unref_locked(n);
        unref_locked(p);
        free(name);
        free(spath);
    }
    unlock_tree();
    return NULL;
}

/* ------------------------------------------------------------------ */
/* Storage information                                                 */

static void refresh_storages(int wait)
{
    if (wait) {
        lock_dev();
    } else if (pthread_mutex_trylock(&G.dev) != 0) {
        return;
    }
    if (!G.bk->gone) {
        bk_storage *s = NULL;
        int n = 0;
        if (G.bk->get_storages(G.bk, &s, &n) == 0) {
            lock_tree();
            bk_free_storages(G.st, G.nst);
            G.st = s;
            G.nst = n;
            G.st_at = now_s();
            unlock_tree();
        }
        check_gone();
    }
    unlock_dev();
}

/* Which signal ended the session, for the log. libfuse installs its own
 * handlers (they unmount); ours records the signal and calls theirs. */
static volatile sig_atomic_t end_signal;
static const int end_sigs[3] = { SIGTERM, SIGINT, SIGHUP };
static struct sigaction fuse_sa[3];

static void on_end_signal(int sig)
{
    end_signal = sig;
    for (int i = 0; i < 3; i++) {
        if (end_sigs[i] != sig)
            continue;
        if (!(fuse_sa[i].sa_flags & SA_SIGINFO) && fuse_sa[i].sa_handler != SIG_DFL &&
            fuse_sa[i].sa_handler != SIG_IGN) {
            fuse_sa[i].sa_handler(sig);
        } else {
            signal(sig, SIG_DFL);
            raise(sig);
        }
    }
}

static void hook_end_signals(void)
{
    for (int i = 0; i < 3; i++) {
        struct sigaction sa;
        memset(&sa, 0, sizeof(sa));
        if (sigaction(end_sigs[i], NULL, &fuse_sa[i]) != 0)
            continue;
        sa.sa_handler = on_end_signal;
        sigemptyset(&sa.sa_mask);
        sigaction(end_sigs[i], &sa, NULL);
    }
}

/* ------------------------------------------------------------------ */
/* FUSE operations                                                     */

static void *op_init(struct fuse_conn_info *conn, struct fuse_config *cfg)
{
    (void)conn;
    cfg->hard_remove = 1;      /* no .fuse_hidden files on the phone */
    cfg->nullpath_ok = 1;
    cfg->use_ino = 1;          /* our st_ino, same in readdir and stat */
    cfg->entry_timeout = 1.0;
    cfg->attr_timeout = 1.0;
    cfg->negative_timeout = 1.0;
    G.fuse = fuse_get_context()->fuse;
    hook_end_signals();
    logmsg("mounted");
    ev("mounted", EV_S("mountpoint", G.cfg.mountpoint),
       EV_S("volname", G.cfg.volname), EV_END);
    return NULL;
}

static void enqueue_all_dirty(node *n)
{
    for (node *c = n->child; c; c = c->next) {
        if (c->is_dir) {
            enqueue_all_dirty(c);
        } else if (c->dirty && !c->ghost && c->state == ST_IDLE && c->sfd >= 0) {
            c->fsync_req = 1;
            enqueue(c);
        }
    }
}

static void op_destroy(void *data)
{
    (void)data;
    lock_tree();
    enqueue_all_dirty(G.root);
    if (G.qcount > 0)
        ev("draining", EV_I("queued_files", G.qcount),
           EV_I("queued_bytes", G.qbytes), EV_END);
    G.stopping = 1;
    pthread_cond_broadcast(&G.cv);
    unlock_tree();
    if (G.worker_started) {
        pthread_join(G.worker, NULL);
        G.worker_started = 0;
    }
}

static int op_getattr(const char *path, struct stat *st, struct fuse_file_info *fi)
{
    int err;
    node *n = node_from(path, fi, &err);
    if (!n)
        return err;
    lock_tree();
    fill_stat(n, st);
    unref_locked(n);
    unlock_tree();
    return 0;
}

static int op_access(const char *path, int mask)
{
    node *n;
    int r = lookup(path, &n);
    if (r)
        return r;
    if ((mask & W_OK) && n->virt)
        r = -EACCES;
    put(n);
    return r;
}

static fhandle *fh_new(node *n);
static void fh_free(fhandle *fh);

/* With nullpath_ok libfuse gives readdir() no path: directories get a
 * handle holding their node, like files. */
static int op_opendir(const char *path, struct fuse_file_info *fi)
{
    node *d;
    int r = lookup(path, &d);
    if (r)
        return r;
    if (!d->is_dir) {
        put(d);
        return -ENOTDIR;
    }
    fi->fh = (uint64_t)(uintptr_t)fh_new(d);   /* keeps the lookup ref */
    return 0;
}

static int op_releasedir(const char *path, struct fuse_file_info *fi)
{
    (void)path;
    fhandle *fh = (fhandle *)(uintptr_t)fi->fh;
    if (fh) {
        node *d = fh->n;
        fh_free(fh);
        fi->fh = 0;
        put(d);
    }
    return 0;
}

static int op_readdir(const char *path, void *buf, fuse_fill_dir_t filler,
                      off_t off, struct fuse_file_info *fi,
                      enum fuse_readdir_flags flags)
{
    (void)off; (void)flags;
    int r;
    node *d = node_from(path, fi, &r);
    if (!d)
        return r;
    if (!d->is_dir) {
        put(d);
        return -ENOTDIR;
    }
    lock_tree();
    int stale = !d->listed || d->gen != (unsigned)refresh_gen ||
                now_s() - d->listed_at > dir_ttl(d);
    int must_wait = !d->listed;
    unlock_tree();
    if (stale) {
        r = dir_load(d, 0, must_wait);
        if (r == -ENXIO) {
            put(d);
            return -EIO;
        }
    }
    filler(buf, ".", NULL, 0, 0);
    filler(buf, "..", NULL, 0, 0);
    lock_tree();
    for (node *c = d->child; c; c = c->next) {
        struct stat st;
        fill_stat(c, &st);
        if (filler(buf, c->name, &st, 0, FUSE_FILL_DIR_PLUS))
            break;
    }
    unref_locked(d);
    unlock_tree();
    return 0;
}

static fhandle *fh_new(node *n)
{
    fhandle *fh = calloc(1, sizeof(*fh));
    fh->n = n;
    pthread_mutex_init(&fh->lk, NULL);
    pthread_cond_init(&fh->pf_cv, NULL);
    fh->ra_win = RA_MIN;
    return fh;
}

static void fh_free(fhandle *fh)
{
    pthread_mutex_lock(&fh->lk);
    int running = fh->pf_state == PF_RUNNING;
    pthread_mutex_unlock(&fh->lk);
    if (running || fh->pf_state == PF_DONE)
        pthread_join(fh->pf_thread, NULL);
    if (fh->rd_bytes >= (64u << 20) && fh->n && fh->n->name) {
        double dt = now_s() - fh->rd_start;
        logmsg("read \"%s\": %.0f MB in %.1f s (%.1f MB/s)", fh->n->name,
               fh->rd_bytes / 1e6, dt, dt > 0 ? fh->rd_bytes / 1e6 / dt : 0.0);
    }
    pthread_cond_destroy(&fh->pf_cv);
    pthread_mutex_destroy(&fh->lk);
    free(fh->ra);
    free(fh->pf);
    free(fh);
}

/* Called with the device lock held after every read from the phone: the
 * overall USB read rate, every 30 s while files are being read. */
static void link_account(uint32_t got)
{
    double t = now_s();
    if (!G.link_t0)
        G.link_t0 = t;
    G.link_bytes += got;
    G.read_total += got;
    if (t - G.link_t0 >= 30) {
        if (G.link_bytes >= (32u << 20))
            logmsg("USB: %.0f MB read in %.0f s (%.1f MB/s)", G.link_bytes / 1e6,
                   t - G.link_t0, G.link_bytes / 1e6 / (t - G.link_t0));
        G.link_bytes = 0;
        G.link_t0 = t;
    }
}

static void *prefetch_main(void *arg)
{
    fhandle *fh = arg;
    uint32_t got = 0;
    lock_dev();
    int r = G.bk->read(G.bk, fh->pf_id, fh->pf_off, fh->pf_len, fh->pf, &got);
    if (!r)
        link_account(got);
    check_gone();
    unlock_dev();
    pthread_mutex_lock(&fh->lk);
    fh->pf_err = r;
    fh->pf_len = r ? 0 : got;
    fh->pf_state = PF_DONE;
    pthread_cond_broadcast(&fh->pf_cv);
    pthread_mutex_unlock(&fh->lk);
    return NULL;
}

/* fh->lk held. Starts fetching [off, off+len) in the background. */
static void prefetch_start(fhandle *fh, uint32_t id, uint64_t off, uint32_t len)
{
    if (fh->pf_state != PF_NONE || len == 0 || getenv("MOUNTOID_NO_PREFETCH"))
        return;
    if (len > fh->pf_cap) {
        char *nb = realloc(fh->pf, len);
        if (!nb)
            return;
        fh->pf = nb;
        fh->pf_cap = len;
    }
    fh->pf_id = id;
    fh->pf_off = off;
    fh->pf_len = len;
    fh->pf_err = 0;
    fh->pf_state = PF_RUNNING;
    if (pthread_create(&fh->pf_thread, NULL, prefetch_main, fh) != 0)
        fh->pf_state = PF_NONE;
}

/* fh->lk held. Waits for a running prefetch and takes its result: the
 * window becomes the current one if it covers off, else it is dropped.
 * Several readers can wait here (the kernel reads ahead in parallel):
 * once one of them has swapped the window in, the others find their data
 * in it and leave the next prefetch alone. */
static void prefetch_collect(fhandle *fh, uint64_t off, size_t size)
{
    for (;;) {
        if (fh->ra_len && off >= fh->ra_off && off + size <= fh->ra_off + fh->ra_len)
            return;
        if (fh->pf_state == PF_NONE)
            return;
        if (fh->pf_state == PF_RUNNING) {
            pthread_cond_wait(&fh->pf_cv, &fh->lk);
            continue;
        }
        pthread_join(fh->pf_thread, NULL);
        fh->pf_state = PF_NONE;
        if (!fh->pf_err && fh->pf_len && off >= fh->pf_off && off < fh->pf_off + fh->pf_len) {
            char *t = fh->ra;
            uint32_t tc = fh->ra_cap;
            fh->ra = fh->pf;
            fh->ra_cap = fh->pf_cap;
            fh->ra_off = fh->pf_off;
            fh->ra_len = fh->pf_len;
            fh->pf = t;
            fh->pf_cap = tc;
        }
        return;
    }
}

static int do_truncate(node *n, off_t size);

/* Tree lock held. A file about to be written from its start (just created,
 * or opened empty: the Finder creates the file, closes it, then reopens it
 * to write the data) is sent to the phone while it is written. */
static void live_arm_locked(node *n)
{
    if (n->live || n->is_dir || n->virt || n->ghost || !n->in_tree || n->size != 0 ||
        n->state != ST_IDLE || !G.bk->begin_edit || !G.bk->send_part || !G.bk->end_edit ||
        getenv("MOUNTOID_NO_LIVE") || getenv("MOUNTOID_ASYNC_UPLOAD"))
        return;
    n->live = 1;
    n->live_sent = 0;
    n->live_niv = 0;
    n->live_rewrites = 0;
    n->werr = 0;
}

static int op_open(const char *path, struct fuse_file_info *fi)
{
    node *n;
    int r = lookup(path, &n);
    if (r)
        return r;
    if (n->is_dir) {
        put(n);
        return -EISDIR;
    }
    if (n->virt && (fi->flags & O_ACCMODE) != O_RDONLY && (fi->flags & O_TRUNC)) {
        put(n);
        return -EACCES;
    }
    lock_tree();
    n->open_count++;
    unlock_tree();
    fhandle *fh = fh_new(n);    /* keeps the lookup reference */
    fi->fh = (uint64_t)(uintptr_t)fh;
    fi->direct_io = 0;
    fi->keep_cache = 0;
    if ((fi->flags & O_TRUNC) && !n->virt) {
        r = do_truncate(n, 0);
        if (r) {
            lock_tree();
            n->open_count--;
            unref_locked(n);
            unlock_tree();
            fh_free(fh);
            fi->fh = 0;
            return r;
        }
    }
    if ((fi->flags & O_ACCMODE) != O_RDONLY) {
        lock_tree();
        if (n->open_count == 1)
            live_arm_locked(n);
        unlock_tree();
    }
    return 0;
}

/* ------------------------------------------------------------------ */
/* Live upload (see struct node)                                        */

#define LIVE_CHUNK (4u << 20)

/* Tree lock held. Gives up the live upload of n: the regular upload
 * (at close) replaces the temporary object, if one was created. */
static void live_drop_locked(node *n, const char *why)
{
    while (n->live_busy)
        pthread_cond_wait(&G.cv, &G.tree);
    if (!n->live)
        return;
    n->live = 0;
    n->live_niv = 0;
    if (n->live_id) {
        ih_remove(n);
        n->id = n->live_id;
        ih_insert(n);
        n->live_id = 0;
        logmsg("live upload of \"%s\" stopped (%s): sent again at close", n->name, why);
        ev("upload_done", EV_S("name", n->name), EV_I("queued_files", G.qcount),
           EV_I("queued_bytes", G.qbytes), EV_I("handed_over", 1), EV_END);
    }
}

/* Tree lock held. Adds [a, b) to the written ranges (merged, sorted).
 * -1 when the writes are too scattered to follow. */
static int live_record_locked(node *n, uint64_t a, uint64_t b)
{
    uint64_t *v = n->live_iv;
    int k = n->live_niv;
    int i = 0;
    while (i < k && v[2 * i + 1] < a)      /* ranges entirely before a */
        i++;
    int j = i;
    while (j < k && v[2 * j] <= b) {       /* ranges touching [a, b) */
        if (v[2 * j] < a)
            a = v[2 * j];
        if (v[2 * j + 1] > b)
            b = v[2 * j + 1];
        j++;
    }
    int nk = k - (j - i) + 1;
    if (nk > 256)
        return -1;
    if (nk > n->live_ivcap) {
        int cap = n->live_ivcap ? n->live_ivcap * 2 : 8;
        uint64_t *nv = realloc(v, sizeof(uint64_t) * 2 * cap);
        if (!nv)
            return -1;
        n->live_iv = v = nv;
        n->live_ivcap = cap;
    }
    memmove(v + 2 * (i + 1), v + 2 * j, sizeof(uint64_t) * 2 * (k - j));
    v[2 * i] = a;
    v[2 * i + 1] = b;
    n->live_niv = nk;
    return 0;
}

/* Tree lock held. Forgets what was written past size (truncation). */
static void live_clip_locked(node *n, uint64_t size)
{
    int k = 0;
    for (int i = 0; i < n->live_niv; i++) {
        uint64_t a = n->live_iv[2 * i], b = n->live_iv[2 * i + 1];
        if (a >= size)
            break;
        n->live_iv[2 * k] = a;
        n->live_iv[2 * k + 1] = b < size ? b : size;
        k++;
    }
    n->live_niv = k;
}

/* Tree lock held. Bytes written without a gap from the start. */
static uint64_t live_ready_locked(node *n)
{
    return n->live_niv > 0 && n->live_iv[0] == 0 ? n->live_iv[1] : 0;
}

/* Sends len bytes at off of n to the phone, creating the temporary object
 * on the first call. No lock held; takes the device lock. */
static int live_send(node *n, uint64_t off, const char *buf, uint32_t len)
{
    lock_tree();
    uint32_t id = n->live_id;
    node *p = n->parent;
    int ok = p && n->in_tree && (p->is_storage || p->id != 0);
    uint32_t storage = ok ? p->storage : 0;
    uint32_t parent = ok ? (p->is_storage ? BK_ROOT : p->id) : 0;
    char tmp[300], name[256];
    snprintf(tmp, sizeof(tmp), ".mountoid-%ld-%lu~%.200s", (long)getpid(),
             __sync_add_and_fetch(&G.seq, 1), n->name);
    snprintf(name, sizeof(name), "%s", n->name);
    uint64_t total = n->size;
    uint32_t old = n->id;         /* the file was already on the phone (empty) */
    unlock_tree();
    if (!ok)
        return -ENOENT;
    if (total < off + len)
        total = off + len;
    int r = 0;
    lock_dev();
    if (id == 0) {
        ev("upload_start", EV_S("name", name), EV_I("size", total),
           EV_I("queued_files", G.qcount), EV_I("queued_bytes", G.qbytes), EV_END);
        int fd = open("/dev/null", O_RDONLY);
        r = fd < 0 ? -errno : G.bk->upload(G.bk, fd, 0, storage, parent, tmp, &id, NULL, NULL);
        if (fd >= 0)
            close(fd);
        if (!r && (r = G.bk->begin_edit(G.bk, id)) != 0) {
            G.bk->remove(G.bk, id);
            id = 0;
        }
        /* Its new content replaces the old object: like on a USB stick,
         * a file emptied by its writer is empty from now on. */
        if (!r && old && (r = G.bk->remove(G.bk, old)) != 0) {
            G.bk->remove(G.bk, id);
            id = 0;
        }
        if (!r) {
            lock_tree();
            if (old && n->id == old) {
                ih_remove(n);
                n->id = 0;
            }
            n->live_id = id;
            unlock_tree();
            logmsg("sending \"%s\" while it is being copied", name);
        }
    }
    if (!r)
        r = G.bk->send_part(G.bk, id, off, buf, len);
    if (!r) {
        G.sent_total += len;
        ev("upload_progress", EV_S("name", name), EV_I("done", off + len),
           EV_I("total", total), EV_I("bytes", G.sent_total), EV_END);
    }
    check_gone();
    unlock_dev();
    return r;
}

/* Tree lock held, live_busy cleared. A send failed: if the copy cannot
 * succeed (phone full, refused, unplugged), the writer is told now and what
 * was sent is taken back from the phone (*rm: object to remove once the
 * lock is released); otherwise the regular upload takes over at close.
 * Returns the error for the writer, or 0. */
static int live_failed_locked(node *n, int r, uint32_t *rm)
{
    *rm = 0;
    if (!n->live)
        return n->werr ? writer_err(n->werr) : 0;
    if (r == -ENOSPC || r == -EACCES || r == -ENXIO) {
        *rm = r == -ENXIO ? 0 : n->live_id;
        n->live = 0;
        n->live_id = 0;
        n->live_niv = 0;
        n->werr = r;
        n->fail_err = r;
        G.failed++;
        logmsg("NOT sent \"%s\": %s (copy reported as failed, the original stays on the Mac)",
               n->name, strerror(-r));
        ev("upload_failed", EV_S("name", n->name), EV_S("error", strerror(-r)),
           EV_S("reason", fail_reason(r)), EV_I("reported", 1), EV_S("saved_to", ""), EV_END);
        return writer_err(r);
    }
    live_drop_locked(n, strerror(-r));
    return 0;
}

static void live_remove(uint32_t id)
{
    if (!id)
        return;
    lock_dev();
    G.bk->remove(G.bk, id);
    check_gone();
    unlock_dev();
}

/* Sends to the phone, by pieces of LIVE_CHUNK read back from the staging
 * file, what was written without a gap from the start (all: everything up
 * to the size, at close). Runs in the writer's thread, which waits: the
 * Finder's progress follows the real transfer. */
static int live_pump(node *n, int all)
{
    char *buf = NULL;
    int ret = 0;
    for (;;) {
        lock_tree();
        if (!n->live || n->live_busy || n->sfd < 0) {
            unlock_tree();
            break;
        }
        uint64_t ready = all ? n->size : live_ready_locked(n);
        uint64_t avail = ready > n->live_sent ? ready - n->live_sent : 0;
        if (avail == 0 || (!all && avail < LIVE_CHUNK)) {
            unlock_tree();
            break;
        }
        uint32_t clen = avail < LIVE_CHUNK ? (uint32_t)avail : LIVE_CHUNK;
        uint64_t coff = n->live_sent;
        int fd = n->sfd;
        n->live_busy = 1;
        unlock_tree();
        int r = 0;
        if (!buf && !(buf = malloc(LIVE_CHUNK)))
            r = -ENOMEM;
        if (!r) {
            ssize_t got = pread(fd, buf, clen, (off_t)coff);
            if (got != (ssize_t)clen)
                r = got < 0 ? -errno : -EIO;
        }
        if (!r)
            r = live_send(n, coff, buf, clen);
        uint32_t rm = 0;
        lock_tree();
        n->live_busy = 0;
        pthread_cond_broadcast(&G.cv);
        if (r)
            ret = live_failed_locked(n, r, &rm);
        else
            n->live_sent += clen;
        unlock_tree();
        if (r) {
            live_remove(rm);
            break;
        }
    }
    free(buf);
    return ret;
}

/* Called from write(), after the staging file got the data. */
static int live_write(node *n, const char *buf, size_t k, uint64_t off)
{
    uint64_t end = off + k;
    lock_tree();
    if (!n->live) {
        unlock_tree();
        return 0;
    }
    if (n->state != ST_IDLE) {
        live_drop_locked(n, "already being sent");
        unlock_tree();
        return 0;
    }
    while (n->live_busy)                  /* another write is sending */
        pthread_cond_wait(&G.cv, &G.tree);
    if (!n->live) {
        unlock_tree();
        return 0;
    }
    if (off < n->live_sent) {
        /* Written again after being sent (the last page of the file, for
         * instance): those bytes are sent again. */
        uint64_t upto = end < n->live_sent ? end : n->live_sent;
        n->live_busy = 1;
        n->live_rewrites += upto - off;
        unlock_tree();
        int r = live_send(n, off, buf, (uint32_t)(upto - off));
        uint32_t rm = 0;
        lock_tree();
        n->live_busy = 0;
        pthread_cond_broadcast(&G.cv);
        if (r) {
            int e = live_failed_locked(n, r, &rm);
            unlock_tree();
            live_remove(rm);
            return e;
        }
        if (!n->live) {
            unlock_tree();
            return 0;
        }
    }
    if (live_record_locked(n, off, end) < 0) {
        live_drop_locked(n, "written in too many places at once");
        unlock_tree();
        return 0;
    }
    unlock_tree();
    return live_pump(n, 0);
}

/* Last close of a live file: sends the rest, ends the edit and gives the
 * object its real name. 0: the file is on the phone; 1: not live (or given
 * up), the regular upload must send it; < 0: error for the writer. */
static int live_finish(node *n)
{
    lock_tree();
    while (n->live_busy)
        pthread_cond_wait(&G.cv, &G.tree);
    if (n->werr) {
        int e = writer_err(n->werr);
        unlock_tree();
        return e;
    }
    if (!n->live || n->live_id == 0) {
        /* Never reached LIVE_CHUNK: a small file, sent the regular way. */
        live_drop_locked(n, "small");
        unlock_tree();
        return 1;
    }
    unlock_tree();
    int r = live_pump(n, 1);
    if (r)
        return r;
    lock_tree();
    if (!n->live) {
        unlock_tree();
        return 1;
    }
    uint32_t id = n->live_id;
    char *name = strdup(n->name);
    unsigned wgen = n->wgen;
    int complete = n->live_sent == n->size;
    unlock_tree();
    if (complete) {
        lock_dev();
        r = G.bk->end_edit(G.bk, id);
        if (!r)
            r = G.bk->rename(G.bk, id, name);
        check_gone();
        unlock_dev();
    }
    lock_tree();
    if (complete && !r && n->live && n->wgen == wgen && n->in_tree) {
        n->live = 0;
        n->live_id = 0;
        n->live_niv = 0;
        ih_remove(n);
        n->id = id;
        ih_insert(n);
        n->dirty = 0;
        n->failed = 0;
        G.uploaded++;
        ev("upload_done", EV_S("name", name), EV_I("queued_files", G.qcount),
           EV_I("queued_bytes", G.qbytes), EV_END);
        if (n->live_rewrites)
            logmsg("sent \"%s\" while it was being copied (%.1f MB, %.1f MB written twice)",
                   name, n->size / 1e6, n->live_rewrites / 1e6);
        else
            logmsg("sent \"%s\" while it was being copied (%.1f MB)", name, n->size / 1e6);
        unlock_tree();
        free(name);
        return 0;
    }
    live_drop_locked(n, !complete ? "incomplete" : r ? strerror(-r) : "changed");
    unlock_tree();
    free(name);
    return 1;
}

#define UPLOAD_WAIT_S 40

static int upload_wait_s(void)
{
    const char *e = getenv("MOUNTOID_UPLOAD_WAIT");     /* tests */
    return e && atoi(e) > 0 ? atoi(e) : UPLOAD_WAIT_S;
}

/* Regular upload of n, now, waiting for it (fsync, last close). */
static int upload_and_wait(node *n)
{
    lock_tree();
    if (!n->dirty || n->ghost || !n->in_tree) {
        unlock_tree();
        return 0;
    }
    n->fsync_req = 1;
    enqueue(n);
    /* macFUSE drops the whole volume when a request takes longer than its
     * timeout (60 s by default): past UPLOAD_WAIT_S the writer gets its
     * answer and the upload goes on in the background (a copy is then kept
     * on the Mac if it fails). */
    struct timespec dl;
    clock_gettime(CLOCK_REALTIME, &dl);
    dl.tv_sec += upload_wait_s();
    int timed_out = 0;
    while (n->state != ST_IDLE && !timed_out)
        timed_out = pthread_cond_timedwait(&G.cv, &G.tree, &dl) == ETIMEDOUT;
    if (n->state != ST_IDLE) {
        n->fsync_req = 0;
        logmsg("\"%s\" still being sent after %d s: going on in the background",
               n->name, upload_wait_s());
        unlock_tree();
        return 0;
    }
    int r = n->failed ? writer_err(n->fail_err) : 0;
    unlock_tree();
    return r;
}

static int op_create(const char *path, mode_t mode, struct fuse_file_info *fi)
{
    (void)mode;
    node *p;
    const char *name;
    int r = lookup_parent(path, &p, &name);
    if (r)
        return r;
    if (p->is_vroot) {
        put(p);
        return -EACCES;
    }
    if (!p->listed && (r = dir_load(p, 0, 1)) != 0) {
        put(p);
        return r == -ENXIO ? -EIO : r;
    }
    int fd;
    char *spath;
    r = make_staging_file(&fd, &spath);
    if (r) {
        put(p);
        return r;
    }
    lock_tree();
    if (nh_find(p, name, strlen(name)) || !(p->in_tree || p == G.root)) {
        int e = p->in_tree || p == G.root ? -EEXIST : -ENOENT;
        unref_locked(p);
        unlock_tree();
        close(fd);
        unlink(spath);
        free(spath);
        return e;
    }
    node *n = node_new(name);
    n->storage = p->storage;
    n->ghost = is_ghost_name(name);
    n->sfd = fd;
    n->spath = spath;
    n->dirty = 1;
    n->wgen = 1;
    attach(p, n);
    ref(n);               /* handle reference */
    n->open_count = 1;
    live_arm_locked(n);
    unref_locked(p);
    unlock_tree();
    fi->fh = (uint64_t)(uintptr_t)fh_new(n);
    fi->direct_io = 0;
    fi->keep_cache = 0;
    return 0;
}

static void read_progress(fhandle *fh, uint64_t pos, uint64_t fsize);

static int op_read(const char *path, char *buf, size_t size, off_t off,
                   struct fuse_file_info *fi)
{
    (void)path;
    fhandle *fh = (fhandle *)(uintptr_t)fi->fh;
    node *n = fh->n;
    if (off < 0)
        return -EINVAL;

    lock_tree();
    if (n->virt) {
        int k = 0;
        if (n == G.icon_node && (uint64_t)off < G.icon_size) {
            size_t avail = G.icon_size - (size_t)off;
            k = (int)(size < avail ? size : avail);
            memcpy(buf, G.icon_data + off, (size_t)k);
        }
        unlock_tree();
        return k;
    }
    if (n->sfd >= 0) {
        int fd = n->sfd;      /* stays open while we hold a handle */
        unlock_tree();
        ssize_t k = pread(fd, buf, size, off);
        return k < 0 ? -errno : (int)k;
    }
    uint32_t id = n->id;
    uint64_t fsize = n->size;
    unlock_tree();

    if (id == 0)
        return -EIO;         /* local file whose upload failed */
    if ((uint64_t)off >= fsize)
        return 0;
    if ((uint64_t)off + size > fsize)
        size = (size_t)(fsize - (uint64_t)off);

    if (!G.bk->has_partial_read) {
        int r = stage(n, 0, 0);
        if (r)
            return r;
        lock_tree();
        int fd = n->sfd;
        unlock_tree();
        ssize_t k = pread(fd, buf, size, off);
        return k < 0 ? -errno : (int)k;
    }

    pthread_mutex_lock(&fh->lk);
    uint64_t uoff = (uint64_t)off;
    if (!fh->rd_start)
        fh->rd_start = now_s();
    prefetch_collect(fh, uoff, size);
    if (fh->ra_len && uoff >= fh->ra_off && uoff + size <= fh->ra_off + fh->ra_len) {
        memcpy(buf, fh->ra + (uoff - fh->ra_off), size);
        fh->rd_bytes += size;
        read_progress(fh, uoff + size, fsize);
        /* Reading through a big window: the next one is fetched right
         * away, so the USB link never waits for the Mac. */
        uint64_t next = fh->ra_off + fh->ra_len;
        if (fh->ra_len >= RA_PREFETCH && next < fsize) {
            uint32_t w = fh->ra_win * 2 > RA_MAX ? RA_MAX : fh->ra_win * 2;
            uint64_t len = fsize - next < w ? fsize - next : w;
            if (fh->pf_state == PF_NONE)
                fh->ra_win = w;
            prefetch_start(fh, id, next, (uint32_t)len);
        }
        pthread_mutex_unlock(&fh->lk);
        return (int)size;
    }
    int sequential = fh->ra_len && uoff == fh->ra_off + fh->ra_len;
    uint32_t win = sequential ? fh->ra_win * 2 : RA_MIN;
    if (win > RA_MAX)
        win = RA_MAX;
    fh->ra_win = win;
    uint64_t want = size > win ? size : win;
    if (uoff + want > fsize)
        want = fsize - uoff;
    if (want > fh->ra_cap) {
        char *nb = realloc(fh->ra, (size_t)want);
        if (!nb) {
            pthread_mutex_unlock(&fh->lk);
            return -ENOMEM;
        }
        fh->ra = nb;
        fh->ra_cap = (uint32_t)want;
    }
    uint32_t got = 0;
    lock_dev();
    int r = G.bk->read(G.bk, id, uoff, (uint32_t)want, fh->ra, &got);
    if (!r)
        link_account(got);
    check_gone();
    unlock_dev();
    if (r) {
        fh->ra_len = 0;
        pthread_mutex_unlock(&fh->lk);
        return r == -ENXIO ? -EIO : r;
    }
    fh->ra_off = uoff;
    fh->ra_len = got;
    size_t k = got < size ? got : size;
    memcpy(buf, fh->ra, k);
    fh->rd_bytes += k;
    read_progress(fh, uoff + k, fsize);
    pthread_mutex_unlock(&fh->lk);
    return (int)k;
}

/* Read progress for the app (at most twice a second, only for a file
 * really being read, not for Finder's thumbnail peeks). */
static void read_progress(fhandle *fh, uint64_t pos, uint64_t fsize)
{
    if (fh->rd_bytes < (1u << 20))
        return;
    double t = now_s();
    pthread_mutex_lock(&G.prog_lk);
    int due = t - G.prog_last >= 0.5 || pos >= fsize;
    if (due)
        G.prog_last = t;
    pthread_mutex_unlock(&G.prog_lk);
    if (!due)
        return;
    char name[256];
    lock_tree();
    snprintf(name, sizeof(name), "%s", fh->n->name ? fh->n->name : "");
    unlock_tree();
    ev("read_progress", EV_S("name", name), EV_I("done", pos), EV_I("total", fsize),
       EV_I("bytes", G.read_total), EV_END);
}

static void throttle(void)
{
    lock_tree();
    if (G.qbytes > G.cfg.backlog_limit) {
        struct timespec ts;
        struct timeval tv;
        gettimeofday(&tv, NULL);
        ts.tv_sec = tv.tv_sec + 20;
        ts.tv_nsec = tv.tv_usec * 1000;
        while (G.qbytes > G.cfg.backlog_limit && !G.bk->gone)
            if (pthread_cond_timedwait(&G.cv, &G.tree, &ts) == ETIMEDOUT)
                break;
    }
    unlock_tree();
}

static int op_write(const char *path, const char *buf, size_t size, off_t off,
                    struct fuse_file_info *fi)
{
    (void)path;
    fhandle *fh = (fhandle *)(uintptr_t)fi->fh;
    node *n = fh->n;
    if (n->virt)
        return -EACCES;
    if (off < 0)
        return -EINVAL;
    lock_tree();
    int werr = n->werr;
    unlock_tree();
    if (werr)
        return writer_err(werr);
    throttle();
    int r = stage(n, 1, 0);
    if (r)
        return r == -ENXIO ? -EIO : r;
    lock_tree();
    int fd = n->sfd;
    unlock_tree();
    ssize_t k = pwrite(fd, buf, size, off);
    if (k < 0)
        return -errno;
    lock_tree();
    uint64_t end = (uint64_t)off + (uint64_t)k;
    mark_modified(n, end > n->size ? end : n->size);
    unlock_tree();
    /* Invalidate read-ahead of this handle. */
    pthread_mutex_lock(&fh->lk);
    fh->ra_len = 0;
    pthread_mutex_unlock(&fh->lk);
    int lr = live_write(n, buf, (size_t)k, (uint64_t)off);
    if (lr)
        return lr;
    return (int)k;
}

static int do_truncate(node *n, off_t size)
{
    if (n->is_dir)
        return -EISDIR;
    if (n->virt)
        return -EACCES;
    if (size < 0)
        return -EINVAL;
    lock_tree();
    int same = n->sfd < 0 && (uint64_t)size == n->size && !n->dirty;
    if (n->live) {
        if ((uint64_t)size < n->live_sent)
            live_drop_locked(n, "truncated");
        else
            live_clip_locked(n, (uint64_t)size);
    }
    unlock_tree();
    if (same)
        return 0;
    int r = stage(n, 1, size == 0);
    if (r)
        return r == -ENXIO ? -EIO : r;
    lock_tree();
    if (ftruncate(n->sfd, size) != 0) {
        r = -errno;
    } else {
        mark_modified(n, (uint64_t)size);
        if (n->open_count == 0)
            enqueue(n);
    }
    unlock_tree();
    return r;
}

static int op_truncate(const char *path, off_t size, struct fuse_file_info *fi)
{
    int err;
    node *n = node_from(path, fi, &err);
    if (!n)
        return err;
    int r = do_truncate(n, size);
    put(n);
    return r;
}

/* Last close of a written file: the copy is finished only once the file is
 * on the phone, so the Finder's progress is the real one (the staging file
 * stays as a safety net until then). */
static int op_flush(const char *path, struct fuse_file_info *fi)
{
    (void)path;
    fhandle *fh = (fhandle *)(uintptr_t)fi->fh;
    if (!fh)
        return 0;
    node *n = fh->n;
    lock_tree();
    int werr = n->werr;
    int todo = n->open_count == 1 && n->dirty && !n->ghost && n->in_tree && !n->virt;
    unlock_tree();
    if (werr)
        return writer_err(werr);
    if (!todo || getenv("MOUNTOID_ASYNC_UPLOAD"))
        return 0;
    int lr = live_finish(n);
    if (lr <= 0)
        return lr;
    return upload_and_wait(n);
}

static int op_release(const char *path, struct fuse_file_info *fi)
{
    (void)path;
    fhandle *fh = (fhandle *)(uintptr_t)fi->fh;
    if (!fh)
        return 0;
    node *n = fh->n;
    fh_free(fh);
    fi->fh = 0;
    /* Normally done by flush; not every macFUSE backend calls it. */
    lock_tree();
    int last_live = n->open_count == 1 && n->live && n->in_tree && !n->ghost;
    unlock_tree();
    if (last_live)
        live_finish(n);
    lock_tree();
    n->open_count--;
    if (n->open_count == 0 && n->werr) {
        n->dirty = 0;
        if (n->state == ST_QUEUED)
            dequeue(n);
        if (n->state == ST_IDLE && !n->staging_busy)
            drop_staging(n);
        if (n->id == 0 && n->in_tree)
            remove_node(n);
    } else if (n->open_count == 0 && n->in_tree && !n->ghost) {
        if (n->dirty)
            enqueue(n);
        else if (n->sfd >= 0 && n->state == ST_IDLE && !n->staging_busy)
            drop_staging(n);
    }
    unref_locked(n);
    unlock_tree();
    return 0;
}

static int op_fsync(const char *path, int datasync, struct fuse_file_info *fi)
{
    (void)path; (void)datasync;
    fhandle *fh = (fhandle *)(uintptr_t)fi->fh;
    if (!fh)
        return 0;
    node *n = fh->n;
    lock_tree();
    live_drop_locked(n, "fsync");
    unlock_tree();
    return upload_and_wait(n);
}

static int op_mkdir(const char *path, mode_t mode)
{
    (void)mode;
    node *p;
    const char *name;
    int r = lookup_parent(path, &p, &name);
    if (r)
        return r;
    if (p->is_vroot) {
        put(p);
        return -EACCES;
    }
    if (is_forbidden_dir(name)) {
        put(p);
        return -EPERM;
    }
    if (!p->listed && (r = dir_load(p, 0, 1)) != 0) {
        put(p);
        return r == -ENXIO ? -EIO : r;
    }
    lock_tree();
    int exists = nh_find(p, name, strlen(name)) != NULL;
    uint32_t storage = p->storage;
    uint32_t parent = p->is_storage ? BK_ROOT : p->id;
    unlock_tree();
    if (exists) {
        put(p);
        return -EEXIST;
    }
    uint32_t id = 0;
    lock_dev();
    char *phone_name = un_nfc(name);      /* Android names are NFC */
    r = G.bk->mkdir(G.bk, storage, parent, phone_name, &id);
    free(phone_name);
    check_gone();
    unlock_dev();
    if (r) {
        put(p);
        return r == -ENXIO ? -EIO : r;
    }
    lock_tree();
    if ((p->in_tree || p == G.root) && !nh_find(p, name, strlen(name))) {
        node *n = node_new(name);
        n->is_dir = 1;
        n->id = id;
        n->ino = INO_DEVICE + id;
        n->storage = storage;
        n->listed = 1;
        n->listed_at = now_s();
        n->gen = (unsigned)refresh_gen;
        attach(p, n);
    }
    unref_locked(p);
    unlock_tree();
    return 0;
}

/* Delete a file node (ref held by caller). */
static int delete_file(node *n)
{
    lock_tree();
    while (n->state == ST_UPLOADING || n->staging_busy || n->live_busy)
        pthread_cond_wait(&G.cv, &G.tree);
    live_drop_locked(n, "deleted");
    if (n->state == ST_QUEUED)
        dequeue(n);
    uint32_t id = n->id;
    if (id == 0) {
        if (n->in_tree)
            remove_node(n);
        unlock_tree();
        return 0;
    }
    unlock_tree();
    lock_dev();
    int r = G.bk->remove(G.bk, id);
    check_gone();
    unlock_dev();
    if (r && r != -ENOENT)
        return r == -ENXIO ? -EIO : r;
    lock_tree();
    if (n->in_tree)
        remove_node(n);
    unlock_tree();
    return 0;
}

static int delete_dir(node *n)
{
    if (n->is_storage || n->is_vroot || n == G.root)
        return -EBUSY;
    int r = dir_load(n, 0, 1);
    if (r)
        return r == -ENXIO ? -EIO : r;
    lock_tree();
    for (node *c = n->child, *next; c; c = next) {
        next = c->next;
        if (c->ghost && c->open_count == 0 && c->state == ST_IDLE)
            remove_node(c);
    }
    if (n->nchildren > 0) {
        unlock_tree();
        return -ENOTEMPTY;
    }
    uint32_t id = n->id;
    unlock_tree();
    lock_dev();
    r = G.bk->remove(G.bk, id);
    check_gone();
    unlock_dev();
    if (r && r != -ENOENT)
        return r == -ENXIO ? -EIO : r;
    lock_tree();
    if (n->in_tree)
        remove_node(n);
    unlock_tree();
    return 0;
}

static int op_unlink(const char *path)
{
    node *n;
    int r = lookup(path, &n);
    if (r)
        return r;
    if (n->is_dir)
        r = -EUNLINKDIR;
    else if (n->virt)
        r = -EACCES;
    else
        r = delete_file(n);
    put(n);
    return r;
}

static int op_rmdir(const char *path)
{
    node *n;
    int r = lookup(path, &n);
    if (r)
        return r;
    r = n->is_dir ? delete_dir(n) : -ENOTDIR;
    put(n);
    return r;
}

static int is_ancestor(const node *a, const node *b)
{
    for (const node *x = b; x; x = x->parent)
        if (x == a)
            return 1;
    return 0;
}

static int op_rename(const char *from, const char *to, unsigned int flags)
{
    if (flags & RENAME_EXCHANGE)
        return -EINVAL;
    node *s, *dp, *dst = NULL;
    const char *newname;
    int r = lookup(from, &s);
    if (r)
        return r;
    r = lookup_parent(to, &dp, &newname);
    if (r) {
        put(s);
        return r;
    }
    if (s->is_storage || s->is_vroot || s->virt || s == G.root) {
        r = -EBUSY;
        goto out;
    }
    if (dp->is_vroot) {
        r = -EACCES;
        goto out;
    }
    lock_tree();
    int loop = s->is_dir && is_ancestor(s, dp);
    /* Renamed while being written: the regular upload takes over. */
    while (s->live_busy)
        pthread_cond_wait(&G.cv, &G.tree);
    live_drop_locked(s, "renamed");
    unlock_tree();
    if (loop) {
        r = -EINVAL;
        goto out;
    }
    if (s->is_dir && is_forbidden_dir(newname)) {
        r = -EPERM;
        goto out;
    }
    lock_tree();
    dst = nh_find(dp, newname, strlen(newname));
    if (dst == s) {
        unlock_tree();
        dst = NULL;
        r = 0;
        goto out;
    }
    if (dst)
        ref(dst);
    unlock_tree();

    if (dst) {
        if (flags & RENAME_NOREPLACE) {
            r = -EEXIST;
            goto out;
        }
        if (dst->virt) {
            r = -EACCES;
            goto out;
        }
        if (dst->is_dir) {
            r = s->is_dir ? delete_dir(dst) : -EISDIR;
        } else {
            r = s->is_dir ? -ENOTDIR : delete_file(dst);
        }
        if (r)
            goto out;
    }

    lock_tree();
    while (s->state == ST_UPLOADING || s->staging_busy)
        pthread_cond_wait(&G.cv, &G.tree);
    if (!s->in_tree || !(dp->in_tree || dp == G.root)) {
        unlock_tree();
        r = -ENOENT;
        goto out;
    }
    uint32_t id = s->id;
    int same_parent = s->parent == dp;
    int cross_storage = s->storage != dp->storage;
    int rename_needed = !un_equal(s->name, strlen(s->name), newname, strlen(newname));
    if (id == 0) {
        /* Not on the phone yet: the upload will use the new place. */
        int was_ghost = s->ghost;
        relink(s, dp, newname);
        s->storage = dp->storage;
        s->ghost = is_ghost_name(newname);
        if (was_ghost && !s->ghost) {
            s->dirty = 1;
            s->wgen++;
            if (s->open_count == 0)
                enqueue(s);
        }
        unlock_tree();
        r = 0;
        goto out;
    }
    uint32_t dstorage = dp->storage;
    uint32_t dparent = dp->is_storage ? BK_ROOT : dp->id;
    unlock_tree();

    lock_dev();
    if (same_parent) {
        char *phone_name = un_nfc(newname);
        r = G.bk->rename(G.bk, id, phone_name);
        free(phone_name);
    } else if (cross_storage || !G.bk->can_move) {
        r = -EXDEV;
    } else {
        r = G.bk->move(G.bk, id, dstorage, dparent);
        if (r && r != -ENXIO)
            r = -EXDEV;   /* let mv/Finder fall back to copy + delete */
        if (r == 0 && rename_needed) {
            char *phone_name = un_nfc(newname);
            int r2 = G.bk->rename(G.bk, id, phone_name);
            free(phone_name);
            if (r2) {
                /* Moved but kept its old name. */
                check_gone();
                unlock_dev();
                lock_tree();
                if (s->in_tree)
                    relink(s, dp, s->name);
                dp->gen = 0;
                unlock_tree();
                r = -EIO;
                goto out;
            }
        }
    }
    check_gone();
    unlock_dev();
    if (r == 0) {
        lock_tree();
        if (s->in_tree)
            relink(s, dp, newname);
        unlock_tree();
    } else if (r == -ENXIO) {
        r = -EIO;
    }
out:
    put(dst);
    put(dp);
    put(s);
    return r;
}

static int op_chmod(const char *path, mode_t mode, struct fuse_file_info *fi)
{
    (void)mode;
    int err;
    node *n = node_from(path, fi, &err);
    if (!n)
        return err;
    put(n);
    return 0;
}

static int op_chown(const char *path, uid_t uid, gid_t gid, struct fuse_file_info *fi)
{
    (void)uid; (void)gid;
    int err;
    node *n = node_from(path, fi, &err);
    if (!n)
        return err;
    put(n);
    return 0;
}

static int op_utimens(const char *path, const struct timespec tv[2],
                      struct fuse_file_info *fi)
{
    int err;
    node *n = node_from(path, fi, &err);
    if (!n)
        return err;
    lock_tree();
    if (!tv || tv[1].tv_nsec == UTIME_NOW)
        n->mtime = time(NULL);
    else if (tv[1].tv_nsec != UTIME_OMIT)
        n->mtime = tv[1].tv_sec;
    unref_locked(n);
    unlock_tree();
    return 0;
}

static int op_statfs(const char *path, struct statvfs *sv)
{
    (void)path;
    int stale;
    lock_tree();
    stale = now_s() - G.st_at > 5.0;
    unlock_tree();
    if (stale)
        refresh_storages(0);
    uint64_t cap = 0, free_b = 0;
    int ro = 1;
    lock_tree();
    for (int i = 0; i < G.nst; i++) {
        cap += G.st[i].capacity;
        free_b += G.st[i].free_bytes;
        if (!G.st[i].read_only)
            ro = 0;
    }
    unlock_tree();
    memset(sv, 0, sizeof(*sv));
    sv->f_bsize = 4096;
    sv->f_frsize = 4096;
    sv->f_blocks = (fsblkcnt_t)(cap / 4096);
    sv->f_bfree = (fsblkcnt_t)(free_b / 4096);
    sv->f_bavail = sv->f_bfree;
    sv->f_files = 10000000;
    sv->f_ffree = 10000000;
    sv->f_favail = 10000000;
    sv->f_namemax = 255;
    if (ro && G.nst > 0)
        sv->f_flag |= ST_RDONLY;
    return 0;
}

/* Extended attributes: kept in memory so that macOS does not fall back
 * to AppleDouble "._" files; never written to the phone. */

static xattr_t **xa_find(node *n, const char *name)
{
    for (xattr_t **pp = &n->xa; *pp; pp = &(*pp)->next)
        if (strcmp((*pp)->name, name) == 0)
            return pp;
    return NULL;
}

static int op_setxattr(const char *path, const char *name, const char *value,
                       size_t size, int flags)
{
    if (size > XATTR_MAX_VALUE)
        return -E2BIG;
    node *n;
    int r = lookup(path, &n);
    if (r)
        return r;
    lock_tree();
    xattr_t **pp = xa_find(n, name);
    if (pp && (flags & XATTR_CREATE))
        r = -EEXIST;
    else if (!pp && (flags & XATTR_REPLACE))
        r = -ENOATTR;
    else if (G.xattr_total + size > XATTR_MAX_TOTAL)
        r = -ENOSPC;
    else {
        char *v = malloc(size ? size : 1);
        memcpy(v, value, size);
        if (pp) {
            G.xattr_total -= (*pp)->len;
            free((*pp)->val);
            (*pp)->val = v;
            (*pp)->len = size;
        } else {
            xattr_t *x = calloc(1, sizeof(*x));
            x->name = strdup(name);
            x->val = v;
            x->len = size;
            x->next = n->xa;
            n->xa = x;
        }
        G.xattr_total += size;
    }
    unref_locked(n);
    unlock_tree();
    return r;
}

static int op_getxattr(const char *path, const char *name, char *value, size_t size)
{
    node *n;
    int r = lookup(path, &n);
    if (r)
        return r;
    lock_tree();
    xattr_t **pp = xa_find(n, name);
    if (!pp) {
        r = -ENOATTR;
    } else if (size == 0) {
        r = (int)(*pp)->len;
    } else if (size < (*pp)->len) {
        r = -ERANGE;
    } else {
        memcpy(value, (*pp)->val, (*pp)->len);
        r = (int)(*pp)->len;
        if (n == G.root && G.icon_data && (*pp)->len >= 10 &&
            !strcmp(name, "com.apple.FinderInfo"))
            value[8] |= 0x04;           /* the phone icon stays */
    }
    unref_locked(n);
    unlock_tree();
    return r;
}

static int op_listxattr(const char *path, char *list, size_t size)
{
    node *n;
    int r = lookup(path, &n);
    if (r)
        return r;
    lock_tree();
    size_t total = 0;
    for (xattr_t *x = n->xa; x; x = x->next)
        total += strlen(x->name) + 1;
    if (size == 0) {
        r = (int)total;
    } else if (size < total) {
        r = -ERANGE;
    } else {
        char *p = list;
        for (xattr_t *x = n->xa; x; x = x->next) {
            size_t l = strlen(x->name) + 1;
            memcpy(p, x->name, l);
            p += l;
        }
        r = (int)total;
    }
    unref_locked(n);
    unlock_tree();
    return r;
}

static int op_removexattr(const char *path, const char *name)
{
    node *n;
    int r = lookup(path, &n);
    if (r)
        return r;
    lock_tree();
    xattr_t **pp = xa_find(n, name);
    if (!pp) {
        r = -ENOATTR;
    } else {
        xattr_t *x = *pp;
        *pp = x->next;
        G.xattr_total -= x->len;
        free(x->name);
        free(x->val);
        free(x);
    }
    unref_locked(n);
    unlock_tree();
    return r;
}

/* ------------------------------------------------------------------ */
/* Error trace: every error returned to macOS goes to stderr, i.e. to   */
/* ~/Library/Logs/Mountoid/helper.log — except the expected ones        */
/* (Finder probing for ".xxx" files, missing extended attributes).      */

static int trace_quiet(const char *op, const char *path, int r)
{
    if (r == -ENOATTR)
        return 1;
    if (r != -ENOENT)
        return 0;
    if (strcmp(op, "getattr") && strcmp(op, "access") && strncmp(op, "xattr", 5))
        return 0;
    const char *b = path ? strrchr(path, '/') : NULL;
    b = b ? b + 1 : path;
    /* Finder checks every folder for a bundle ("Contents"): not news. */
    return !b || b[0] == '.' || is_ghost_name(b) || !strcmp(b, "Contents") ||
           !strcmp(b, "Resources") || !strcmp(b, "Info.plist");
}

static int trace(const char *op, const char *path, struct fuse_file_info *fi, int r)
{
    if (r >= 0 || trace_quiet(op, path, r))
        return r;
    const char *what = path;
    if (!what && fi && fi->fh)
        what = ((fhandle *)(uintptr_t)fi->fh)->n->name;
    logmsg("%s %s -> %s", op, what ? what : "?", strerror(-r));
    return r;
}

#define FI_NONE ((struct fuse_file_info *)0)

static int t_getattr(const char *p, struct stat *st, struct fuse_file_info *fi)
{ return trace("getattr", p, fi, op_getattr(p, st, fi)); }
static int t_access(const char *p, int m)
{ return trace("access", p, FI_NONE, op_access(p, m)); }
static int t_opendir(const char *p, struct fuse_file_info *fi)
{ return trace("opendir", p, FI_NONE, op_opendir(p, fi)); }
static int t_readdir(const char *p, void *b, fuse_fill_dir_t f, off_t o,
                     struct fuse_file_info *fi, enum fuse_readdir_flags fl)
{ return trace("readdir", p, fi, op_readdir(p, b, f, o, fi, fl)); }
static int t_open(const char *p, struct fuse_file_info *fi)
{ return trace("open", p, FI_NONE, op_open(p, fi)); }
static int t_create(const char *p, mode_t m, struct fuse_file_info *fi)
{ return trace("create", p, FI_NONE, op_create(p, m, fi)); }
static int t_read(const char *p, char *b, size_t s, off_t o, struct fuse_file_info *fi)
{ return trace("read", p, fi, op_read(p, b, s, o, fi)); }
static int t_write(const char *p, const char *b, size_t s, off_t o, struct fuse_file_info *fi)
{ return trace("write", p, fi, op_write(p, b, s, o, fi)); }
static int t_truncate(const char *p, off_t s, struct fuse_file_info *fi)
{ return trace("truncate", p, fi, op_truncate(p, s, fi)); }
static int t_fsync(const char *p, int d, struct fuse_file_info *fi)
{ return trace("fsync", p, fi, op_fsync(p, d, fi)); }
static int t_mkdir(const char *p, mode_t m)
{ return trace("mkdir", p, FI_NONE, op_mkdir(p, m)); }
/* Everything that removes or renames something on the phone is logged:
 * the log must be able to tell what happened to a file. */
static int audit_skip(const char *path)
{
    const char *b = path ? strrchr(path, '/') : NULL;
    b = b ? b + 1 : path;
    return !b || is_ghost_name(b) || !strncmp(b, ".mountoid-", 10);
}

static int t_unlink(const char *p)
{
    int r = op_unlink(p);
    if (r == 0 && !audit_skip(p))
        logmsg("deleted %s", p);
    return trace("unlink", p, FI_NONE, r);
}
static int t_rmdir(const char *p)
{
    int r = op_rmdir(p);
    if (r == 0)
        logmsg("deleted folder %s", p);
    return trace("rmdir", p, FI_NONE, r);
}
static int t_rename(const char *a, const char *b, unsigned int fl)
{
    int r = op_rename(a, b, fl);
    if (r == 0 && !audit_skip(a))
        logmsg("renamed %s -> %s", a, b);
    return trace("rename", a, FI_NONE, r);
}
static int t_utimens(const char *p, const struct timespec tv[2], struct fuse_file_info *fi)
{ return trace("utimens", p, fi, op_utimens(p, tv, fi)); }
static int t_setxattr(const char *p, const char *n, const char *v, size_t s, int f)
{ return trace("xattr-set", p, FI_NONE, op_setxattr(p, n, v, s, f)); }
static int t_getxattr(const char *p, const char *n, char *v, size_t s)
{ return trace("xattr-get", p, FI_NONE, op_getxattr(p, n, v, s)); }
static int t_listxattr(const char *p, char *l, size_t s)
{ return trace("xattr-list", p, FI_NONE, op_listxattr(p, l, s)); }

static const struct fuse_operations ops = {
    .init        = op_init,
    .destroy     = op_destroy,
    .getattr     = t_getattr,
    .access      = t_access,
    .opendir     = t_opendir,
    .readdir     = t_readdir,
    .releasedir  = op_releasedir,
    .open        = t_open,
    .create      = t_create,
    .read        = t_read,
    .write       = t_write,
    .truncate    = t_truncate,
    .flush       = op_flush,
    .release     = op_release,
    .fsync       = t_fsync,
    .mkdir       = t_mkdir,
    .unlink      = t_unlink,
    .rmdir       = t_rmdir,
    .rename      = t_rename,
    .chmod       = op_chmod,
    .chown       = op_chown,
    .utimens     = t_utimens,
    .statfs      = op_statfs,
    .setxattr    = t_setxattr,
    .getxattr    = t_getxattr,
    .listxattr   = t_listxattr,
    .removexattr = op_removexattr,
};

/* ------------------------------------------------------------------ */
/* Setup                                                               */

static void on_sigusr1(int sig)
{
    (void)sig;
    refresh_gen++;    /* every folder is relisted on next access */
}

/* If the menu bar app goes away (quit, crash, update), unmount cleanly
 * instead of living on as an orphan that keeps the phone and the volume
 * busy. SIGTERM goes through libfuse: unmount, then pending uploads. */
static void *parent_watch(void *arg)
{
    (void)arg;
    pid_t parent = getppid();
    if (parent == 1)
        return NULL;                    /* started by launchd: nothing to watch */
    for (;;) {
        sleep(1);
        if (getppid() != parent) {
            logmsg("parent process gone: unmounting");
            kill(getpid(), SIGTERM);
            return NULL;
        }
    }
}

static void build_root(void)
{
    if (G.nst == 1) {
        node *r = node_new("/");
        r->is_dir = 1;
        r->is_storage = 1;
        r->id = BK_ROOT;
        r->ino = INO_ROOT;
        r->storage = G.st[0].id;
        r->in_tree = 1;
        G.root = r;
    } else {
        node *r = node_new("/");
        r->is_dir = 1;
        r->is_vroot = 1;
        r->ino = INO_ROOT;
        r->listed = 1;
        r->gen = (unsigned)refresh_gen;
        r->listed_at = 1e18;
        r->in_tree = 1;
        G.root = r;
        for (int i = 0; i < G.nst; i++) {
            char name[256];
            snprintf(name, sizeof(name), "%s", G.st[i].description);
            for (int k = 2; nh_find(r, name, strlen(name)); k++)
                snprintf(name, sizeof(name), "%s (%d)", G.st[i].description, k);
            node *s = node_new(name);
            s->is_dir = 1;
            s->is_storage = 1;
            s->id = BK_ROOT;
            s->ino = INO_STORAGE + (uint64_t)i;
            s->storage = G.st[i].id;
            attach(r, s);
        }
    }
    node *v = node_new(".metadata_never_index");
    v->virt = 1;
    v->ino = INO_VIRTUAL;
    v->storage = G.root->storage;
    attach(G.root, v);

    /* Phone icon for the volume, as on a USB key: the icon file at the
     * root plus the "custom icon" Finder flag on the root folder. */
    if (G.icon_data) {
        node *ic = node_new(".VolumeIcon.icns");
        ic->virt = 1;
        ic->ino = INO_ICON;
        ic->size = G.icon_size;
        ic->storage = G.root->storage;
        attach(G.root, ic);
        G.icon_node = ic;
        xattr_t *x = calloc(1, sizeof(*x));
        x->name = strdup("com.apple.FinderInfo");
        x->len = 32;
        x->val = calloc(1, 32);
        x->val[8] = 0x04;               /* finderFlags: kHasCustomIcon (0x0400) */
        x->next = G.root->xa;
        G.root->xa = x;
        G.xattr_total += 32;
    }
}

/* Volume icon file, read whole at start (a few hundred KB at most). */
static void load_icon(const char *path)
{
    if (!path || !*path)
        return;
    FILE *f = fopen(path, "rb");
    if (!f) {
        logmsg("volume icon %s: %s", path, strerror(errno));
        return;
    }
    char *data = NULL;
    size_t size = 0, cap = 0;
    for (;;) {
        if (size == cap) {
            cap = cap ? cap * 2 : 65536;
            if (cap > 8u << 20) {
                free(data);
                data = NULL;
                break;
            }
            char *nd = realloc(data, cap);
            if (!nd) {
                free(data);
                data = NULL;
                break;
            }
            data = nd;
        }
        size_t k = fread(data + size, 1, cap - size, f);
        size += k;
        if (k == 0)
            break;
    }
    fclose(f);
    if (data && size > 0) {
        G.icon_data = data;
        G.icon_size = size;
    } else {
        free(data);
    }
}

static fs_stats last_stats;

void fs_get_stats(fs_stats *out)
{
    *out = last_stats;
}

int fs_run(const fs_config *cfg, int argc, char **argv)
{
    memset(&G, 0, sizeof(G));
    G.cfg = *cfg;
    G.bk = cfg->bk;
    if (G.cfg.ttl <= 0)
        G.cfg.ttl = 3;
    if (G.cfg.backlog_limit == 0)
        G.cfg.backlog_limit = 4ull << 30;
    pthread_mutex_init(&G.dev, NULL);
    pthread_mutex_init(&G.tree, NULL);
    pthread_cond_init(&G.cv, NULL);
    G.nh = calloc(HASH_SIZE, sizeof(node *));
    G.ih = calloc(HASH_SIZE, sizeof(node *));
    G.uid = getuid();
    G.gid = getgid();
    G.mount_time = time(NULL);

    refresh_storages(1);
    if (G.nst == 0) {
        ev("error", EV_S("message", "aucun stockage accessible (téléphone verrouillé ?)"), EV_END);
        return 2;
    }
    pthread_mutex_init(&G.prog_lk, NULL);
    load_icon(cfg->volicon);
    build_root();

    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = on_sigusr1;
    sigaction(SIGUSR1, &sa, NULL);

    if (pthread_create(&G.worker, NULL, worker_main, NULL) == 0)
        G.worker_started = 1;
    pthread_t watch;
    if (pthread_create(&watch, NULL, parent_watch, NULL) == 0)
        pthread_detach(watch);

    int r = fuse_main(argc, argv, &ops, NULL);

    /* If the mount failed, destroy() never ran: stop the worker here. */
    lock_tree();
    G.stopping = 1;
    pthread_cond_broadcast(&G.cv);
    unlock_tree();
    if (G.worker_started)
        pthread_join(G.worker, NULL);

    last_stats.uploaded = G.uploaded;
    last_stats.failed = G.failed;
    last_stats.device_gone = G.bk->gone;
    last_stats.mounted = G.fuse != NULL;
    if (G.fuse) {
        if (G.bk->gone)
            logmsg("session ended: the phone stopped answering (unplugged?)");
        else if (end_signal)
            logmsg("session ended: signal %d (%s)", (int)end_signal,
                   end_signal == SIGTERM ? "SIGTERM: stop requested" : strsignal(end_signal));
        else {
            logmsg("session ended: volume unmounted (Finder, diskutil or macOS)");
            /* Before closing the phone: some phones re-enumerate when the
             * session closes, which must not look like an unplug. */
            ev("unmounted", EV_END);
        }
    }
    return r;
}
