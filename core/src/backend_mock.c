/*
 * Mountoid — SPDX-License-Identifier: GPL-3.0-or-later
 *
 * backend_mock.c — a local directory that behaves like an MTP device.
 *
 * Every top-level sub-directory of the root is exposed as one "storage".
 * MTP rules are enforced so that fs.c is exercised the same way as with a
 * phone: objects are addressed by numeric handle, an existing object can
 * never be overwritten by an upload, uploads always send a whole file.
 *
 * Environment knobs (tests):
 *   MOCK_NO_PARTIAL=1   pretend GetPartialObject is unsupported
 *   MOCK_NO_MOVE=1      pretend MoveObject is unsupported
 *   MOCK_DELAY_MS=n     sleep n ms in every call (slow device)
 *   MOCK_MBPS=n         reads limited to n MB/s (USB link)
 *   MOCK_GONE_FILE=path once this file exists the device is "unplugged"
 */
#define _GNU_SOURCE
#include "backend.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <unistd.h>

typedef struct {
    uint32_t id;
    uint32_t storage;
    char    *path;
    int      alive;
} mobj;

typedef struct {
    char   *root;
    char  **storage_paths;
    char  **storage_names;
    int     nstorages;
    mobj   *objs;
    int     nobjs, capobjs;
    uint32_t next_id;
    int     delay_ms;
    double  mbps;
    uint64_t max_file;  /* MOCK_MAX_FILE: bigger files refused (phone full) */
    char   *gone_file;
} mock;

static int mock_check(backend *b)
{
    mock *m = b->priv;
    if (m->delay_ms > 0)
        usleep((useconds_t)m->delay_ms * 1000);
    if (b->gone)
        return -ENXIO;
    if (m->gone_file && access(m->gone_file, F_OK) == 0) {
        b->gone = 1;
        return -ENXIO;
    }
    return 0;
}

static int storage_index(mock *m, uint32_t storage)
{
    int i = (int)(storage & 0xFFFF) - 1;
    if ((storage >> 16) != 1 || i < 0 || i >= m->nstorages)
        return -1;
    return i;
}

static mobj *obj_by_id(mock *m, uint32_t id)
{
    if (id == 0 || id >= m->next_id)
        return NULL;
    /* ids are allocated sequentially and never reused: index = id - 1 */
    mobj *o = &m->objs[id - 1];
    return o->alive ? o : NULL;
}

static mobj *obj_by_path(mock *m, const char *path)
{
    for (int i = 0; i < m->nobjs; i++)
        if (m->objs[i].alive && strcmp(m->objs[i].path, path) == 0)
            return &m->objs[i];
    return NULL;
}

static uint32_t obj_add(mock *m, uint32_t storage, const char *path)
{
    mobj *o = obj_by_path(m, path);
    if (o)
        return o->id;
    if (m->nobjs == m->capobjs) {
        m->capobjs = m->capobjs ? m->capobjs * 2 : 256;
        m->objs = realloc(m->objs, sizeof(mobj) * (size_t)m->capobjs);
    }
    o = &m->objs[m->nobjs++];
    o->id = m->next_id++;
    o->storage = storage;
    o->path = strdup(path);
    o->alive = 1;
    return o->id;
}

static void obj_forget_prefix(mock *m, const char *path)
{
    size_t len = strlen(path);
    for (int i = 0; i < m->nobjs; i++) {
        mobj *o = &m->objs[i];
        if (!o->alive)
            continue;
        if (strcmp(o->path, path) == 0 ||
            (strncmp(o->path, path, len) == 0 && o->path[len] == '/')) {
            o->alive = 0;
        }
    }
}

static void obj_repath_prefix(mock *m, const char *from, const char *to)
{
    size_t len = strlen(from);
    for (int i = 0; i < m->nobjs; i++) {
        mobj *o = &m->objs[i];
        if (!o->alive)
            continue;
        if (strcmp(o->path, from) == 0 ||
            (strncmp(o->path, from, len) == 0 && o->path[len] == '/')) {
            char *np = NULL;
            if (asprintf(&np, "%s%s", to, o->path + len) < 0)
                continue;
            free(o->path);
            o->path = np;
        }
    }
}

static const char *dir_path(mock *m, uint32_t storage, uint32_t parent)
{
    if (parent == BK_ROOT || parent == 0) {
        int si = storage_index(m, storage);
        return si < 0 ? NULL : m->storage_paths[si];
    }
    mobj *o = obj_by_id(m, parent);
    return o ? o->path : NULL;
}

static void fill_entry(mobj *o, const struct stat *st, bk_entry *e)
{
    const char *slash = strrchr(o->path, '/');
    e->id = o->id;
    e->storage = o->storage;
    e->parent = 0;
    e->name = strdup(slash ? slash + 1 : o->path);
    e->is_dir = S_ISDIR(st->st_mode);
    e->size = e->is_dir ? 0 : (uint64_t)st->st_size;
    e->mtime = st->st_mtime;
}

static int m_get_storages(backend *b, bk_storage **out, int *n)
{
    mock *m = b->priv;
    int r = mock_check(b);
    if (r)
        return r;
    bk_storage *s = calloc((size_t)m->nstorages, sizeof(*s));
    for (int i = 0; i < m->nstorages; i++) {
        struct statvfs sv;
        s[i].id = (1u << 16) | (uint32_t)(i + 1);
        s[i].description = strdup(m->storage_names[i]);
        if (statvfs(m->storage_paths[i], &sv) == 0) {
            s[i].capacity = (uint64_t)sv.f_blocks * sv.f_frsize;
            s[i].free_bytes = (uint64_t)sv.f_bavail * sv.f_frsize;
        }
    }
    *out = s;
    *n = m->nstorages;
    return 0;
}

static int scan_dir(backend *b, uint32_t storage, uint32_t parent,
                    bk_entry **out, uint32_t **ids, int *n)
{
    mock *m = b->priv;
    const char *dp = dir_path(m, storage, parent);
    if (!dp)
        return -ENOENT;
    char *dpath = strdup(dp); /* obj_add may realloc the table */
    DIR *d = opendir(dpath);
    if (!d) {
        int e = errno;
        free(dpath);
        return -e;
    }
    int cap = 64, cnt = 0;
    bk_entry *ents = out ? calloc((size_t)cap, sizeof(bk_entry)) : NULL;
    uint32_t *idv = ids ? calloc((size_t)cap, sizeof(uint32_t)) : NULL;
    struct dirent *de;
    while ((de = readdir(d))) {
        if (!strcmp(de->d_name, ".") || !strcmp(de->d_name, ".."))
            continue;
        char *p = NULL;
        if (asprintf(&p, "%s/%s", dpath, de->d_name) < 0)
            continue;
        struct stat st;
        if (lstat(p, &st) != 0 || !(S_ISDIR(st.st_mode) || S_ISREG(st.st_mode))) {
            free(p);
            continue;
        }
        uint32_t id = obj_add(m, storage, p);
        if (cnt == cap) {
            cap *= 2;
            if (ents)
                ents = realloc(ents, sizeof(bk_entry) * (size_t)cap);
            if (idv)
                idv = realloc(idv, sizeof(uint32_t) * (size_t)cap);
        }
        if (ents) {
            fill_entry(obj_by_id(m, id), &st, &ents[cnt]);
            ents[cnt].parent = parent;
        }
        if (idv)
            idv[cnt] = id;
        cnt++;
        free(p);
    }
    closedir(d);
    free(dpath);
    if (out)
        *out = ents;
    if (ids)
        *ids = idv;
    *n = cnt;
    return 0;
}

static int m_list(backend *b, uint32_t storage, uint32_t parent,
                  bk_entry **out, int *n)
{
    int r = mock_check(b);
    if (r)
        return r;
    return scan_dir(b, storage, parent, out, NULL, n);
}

static int m_children(backend *b, uint32_t storage, uint32_t parent,
                      uint32_t **ids, int *n)
{
    int r = mock_check(b);
    if (r)
        return r;
    return scan_dir(b, storage, parent, NULL, ids, n);
}

static int m_stat(backend *b, uint32_t id, bk_entry *out)
{
    mock *m = b->priv;
    int r = mock_check(b);
    if (r)
        return r;
    mobj *o = obj_by_id(m, id);
    struct stat st;
    if (!o || lstat(o->path, &st) != 0)
        return -ENOENT;
    fill_entry(o, &st, out);
    return 0;
}

static int m_read(backend *b, uint32_t id, uint64_t off, uint32_t len,
                  void *buf, uint32_t *got)
{
    mock *m = b->priv;
    int r = mock_check(b);
    if (r)
        return r;
    if (!b->has_partial_read)
        return -ENOTSUP;
    mobj *o = obj_by_id(m, id);
    if (!o)
        return -ENOENT;
    if (m->mbps > 0)
        usleep((useconds_t)(len / (m->mbps * 1e6) * 1e6));
    int fd = open(o->path, O_RDONLY);
    if (fd < 0)
        return -errno;
    ssize_t total = 0;
    while (total < (ssize_t)len) {
        ssize_t k = pread(fd, (char *)buf + total, len - (size_t)total, (off_t)off + total);
        if (k < 0) {
            int e = errno;
            close(fd);
            return -e;
        }
        if (k == 0)
            break;
        total += k;
    }
    close(fd);
    *got = (uint32_t)total;
    return 0;
}

/* m: when set, the copy goes at the simulated link speed (MOCK_MBPS) and
 * notices an unplug (MOCK_GONE_FILE) in the middle. */
static int copy_fd(int in, int out, uint64_t limit, bk_progress_fn progress, void *ctx,
                   backend *bk)
{
    mock *m = bk ? bk->priv : NULL;
    char buf[1 << 16];
    uint64_t done = 0;
    off_t pos = 0;
    for (;;) {
        ssize_t k = pread(in, buf, sizeof(buf), pos);
        if (k < 0)
            return -errno;
        if (k == 0)
            break;
        pos += k;
        for (ssize_t w = 0; w < k;) {
            ssize_t x = write(out, buf + w, (size_t)(k - w));
            if (x < 0)
                return -errno;
            w += x;
        }
        done += (uint64_t)k;
        if (m && m->mbps > 0)
            usleep((useconds_t)(k / (m->mbps * 1e6) * 1e6));
        if (m && m->gone_file && access(m->gone_file, F_OK) == 0) {
            bk->gone = 1;
            return -ENXIO;
        }
        if (progress)
            progress(done, limit, ctx);
    }
    return 0;
}

static int m_download(backend *b, uint32_t id, int fd)
{
    mock *m = b->priv;
    int r = mock_check(b);
    if (r)
        return r;
    mobj *o = obj_by_id(m, id);
    if (!o)
        return -ENOENT;
    int in = open(o->path, O_RDONLY);
    if (in < 0)
        return -errno;
    r = copy_fd(in, fd, 0, NULL, NULL, NULL);
    close(in);
    return r;
}

static int m_upload(backend *b, int fd, uint64_t size, uint32_t storage,
                    uint32_t parent, const char *name, uint32_t *new_id,
                    bk_progress_fn progress, void *ctx)
{
    mock *m = b->priv;
    int r = mock_check(b);
    if (r)
        return r;
    const char *dp = dir_path(m, storage, parent);
    if (!dp)
        return -ENOENT;
    if (m->max_file && size > m->max_file)
        return -ENOSPC;
    char *p = NULL;
    if (asprintf(&p, "%s/%s", dp, name) < 0)
        return -ENOMEM;
    int out = open(p, O_WRONLY | O_CREAT | O_EXCL, 0644);
    if (out < 0) {
        r = -errno;
        free(p);
        return r;
    }
    r = copy_fd(fd, out, size, progress, ctx, b);
    close(out);
    if (r < 0 || mock_check(b) < 0) {
        unlink(p);
        free(p);
        return r < 0 ? r : -ENXIO;
    }
    *new_id = obj_add(m, storage, p);
    free(p);
    return 0;
}

static int m_mkdir(backend *b, uint32_t storage, uint32_t parent,
                   const char *name, uint32_t *new_id)
{
    mock *m = b->priv;
    int r = mock_check(b);
    if (r)
        return r;
    const char *dp = dir_path(m, storage, parent);
    if (!dp)
        return -ENOENT;
    char *p = NULL;
    if (asprintf(&p, "%s/%s", dp, name) < 0)
        return -ENOMEM;
    if (mkdir(p, 0755) != 0) {
        r = -errno;
        free(p);
        return r;
    }
    *new_id = obj_add(m, storage, p);
    free(p);
    return 0;
}

static int rm_rf(const char *path)
{
    struct stat st;
    if (lstat(path, &st) != 0)
        return -errno;
    if (S_ISDIR(st.st_mode)) {
        DIR *d = opendir(path);
        if (!d)
            return -errno;
        struct dirent *de;
        while ((de = readdir(d))) {
            if (!strcmp(de->d_name, ".") || !strcmp(de->d_name, ".."))
                continue;
            char *p = NULL;
            if (asprintf(&p, "%s/%s", path, de->d_name) >= 0) {
                rm_rf(p);
                free(p);
            }
        }
        closedir(d);
        return rmdir(path) == 0 ? 0 : -errno;
    }
    return unlink(path) == 0 ? 0 : -errno;
}

static int m_remove(backend *b, uint32_t id)
{
    mock *m = b->priv;
    int r = mock_check(b);
    if (r)
        return r;
    mobj *o = obj_by_id(m, id);
    if (!o)
        return -ENOENT;
    char *p = strdup(o->path);
    r = rm_rf(p);
    if (r == 0)
        obj_forget_prefix(m, p);
    free(p);
    return r;
}

static int m_edit_noop(backend *b, uint32_t id)
{
    mock *m = b->priv;
    int r = mock_check(b);
    if (r)
        return r;
    return obj_by_id(m, id) ? 0 : -ENOENT;
}

static int m_send_part(backend *b, uint32_t id, uint64_t off, const void *buf, uint32_t len)
{
    mock *m = b->priv;
    int r = mock_check(b);
    if (r)
        return r;
    if (m->mbps > 0)
        usleep((useconds_t)(len / (m->mbps * 1e6) * 1e6));
    mobj *o = obj_by_id(m, id);
    if (!o)
        return -ENOENT;
    if (m->max_file && off + len > m->max_file)
        return -ENOSPC;
    int fd = open(o->path, O_WRONLY);
    if (fd < 0)
        return -errno;
    ssize_t k = pwrite(fd, buf, len, (off_t)off);
    int e = errno;
    close(fd);
    return k == (ssize_t)len ? 0 : -(k < 0 ? e : EIO);
}

static int m_rename(backend *b, uint32_t id, const char *new_name)
{
    mock *m = b->priv;
    int r = mock_check(b);
    if (r)
        return r;
    mobj *o = obj_by_id(m, id);
    if (!o)
        return -ENOENT;
    char *from = strdup(o->path);
    char *slash = strrchr(from, '/');
    char *to = NULL;
    if (asprintf(&to, "%.*s/%s", (int)(slash - from), from, new_name) < 0) {
        free(from);
        return -ENOMEM;
    }
    if (access(to, F_OK) == 0) {
        r = -EEXIST; /* MTP cannot replace an existing object */
    } else if (rename(from, to) != 0) {
        r = -errno;
    } else {
        obj_repath_prefix(m, from, to);
    }
    free(from);
    free(to);
    return r;
}

static int m_move(backend *b, uint32_t id, uint32_t storage, uint32_t parent)
{
    mock *m = b->priv;
    int r = mock_check(b);
    if (r)
        return r;
    if (!b->can_move)
        return -ENOTSUP;
    mobj *o = obj_by_id(m, id);
    const char *dp = dir_path(m, storage, parent);
    if (!o || !dp)
        return -ENOENT;
    char *from = strdup(o->path);
    const char *base = strrchr(from, '/') + 1;
    char *to = NULL;
    if (asprintf(&to, "%s/%s", dp, base) < 0) {
        free(from);
        return -ENOMEM;
    }
    if (access(to, F_OK) == 0) {
        r = -EEXIST;
    } else if (rename(from, to) != 0) {
        r = -errno;
    } else {
        obj_repath_prefix(m, from, to);
        o->storage = storage;
    }
    free(from);
    free(to);
    return r;
}

static void m_close(backend *b)
{
    mock *m = b->priv;
    for (int i = 0; i < m->nobjs; i++)
        free(m->objs[i].path);
    for (int i = 0; i < m->nstorages; i++) {
        free(m->storage_paths[i]);
        free(m->storage_names[i]);
    }
    free(m->storage_paths);
    free(m->storage_names);
    free(m->objs);
    free(m->root);
    free(m->gone_file);
    free(m);
    free(b->display_name);
    free(b->serial);
    free(b);
}

static int cmp_str(const void *a, const void *b)
{
    return strcmp(*(char *const *)a, *(char *const *)b);
}

backend *backend_mock_open(const char *root_dir)
{
    DIR *d = opendir(root_dir);
    if (!d)
        return NULL;
    mock *m = calloc(1, sizeof(*m));
    m->root = strdup(root_dir);
    m->next_id = 1;
    struct dirent *de;
    char **names = NULL;
    int n = 0;
    while ((de = readdir(d))) {
        if (de->d_name[0] == '.')
            continue;
        char *p = NULL;
        struct stat st;
        if (asprintf(&p, "%s/%s", root_dir, de->d_name) < 0)
            continue;
        if (stat(p, &st) == 0 && S_ISDIR(st.st_mode)) {
            names = realloc(names, sizeof(char *) * (size_t)(n + 1));
            names[n++] = strdup(de->d_name);
        }
        free(p);
    }
    closedir(d);
    if (n == 0) {
        free(m->root);
        free(m);
        free(names);
        return NULL;
    }
    qsort(names, (size_t)n, sizeof(char *), cmp_str);
    m->nstorages = n;
    m->storage_names = names;
    m->storage_paths = calloc((size_t)n, sizeof(char *));
    for (int i = 0; i < n; i++)
        if (asprintf(&m->storage_paths[i], "%s/%s", root_dir, names[i]) < 0)
            m->storage_paths[i] = NULL;

    const char *e;
    m->delay_ms = (e = getenv("MOCK_DELAY_MS")) ? atoi(e) : 0;
    m->mbps = (e = getenv("MOCK_MBPS")) ? atof(e) : 0;
    m->max_file = (e = getenv("MOCK_MAX_FILE")) ? strtoull(e, NULL, 10) : 0;
    m->gone_file = (e = getenv("MOCK_GONE_FILE")) ? strdup(e) : NULL;

    backend *b = calloc(1, sizeof(*b));
    b->kind = "mock";
    b->display_name = strdup("Mock Phone");
    b->serial = strdup("MOCK0001");
    b->has_partial_read = !((e = getenv("MOCK_NO_PARTIAL")) && *e == '1');
    b->can_move = !((e = getenv("MOCK_NO_MOVE")) && *e == '1');
    b->get_storages = m_get_storages;
    b->list = m_list;
    b->children = m_children;
    b->stat = m_stat;
    b->read = m_read;
    if (!getenv("MOCK_NO_EDIT")) {
        b->begin_edit = m_edit_noop;
        b->send_part = m_send_part;
        b->end_edit = m_edit_noop;
    }
    b->download = m_download;
    b->upload = m_upload;
    b->mkdir = m_mkdir;
    b->remove = m_remove;
    b->rename = m_rename;
    b->move = m_move;
    b->close = m_close;
    b->priv = m;
    return b;
}

void bk_free_entries(bk_entry *e, int n)
{
    if (!e)
        return;
    for (int i = 0; i < n; i++)
        free(e[i].name);
    free(e);
}

void bk_free_storages(bk_storage *s, int n)
{
    if (!s)
        return;
    for (int i = 0; i < n; i++)
        free(s[i].description);
    free(s);
}
