/*
 * Mountoid — SPDX-License-Identifier: GPL-3.0-or-later
 *
 * mountoid-fs — command line helper started by the menu bar app.
 *
 *   mountoid-fs list
 *       JSON array of the MTP devices currently plugged in.
 *
 *   mountoid-fs mount [options]
 *       Opens one device and mounts it; prints JSON status lines on stdout
 *       until the volume is unmounted and every pending upload is done.
 *
 *       --device BUS:DEV      device to open (default: first MTP device)
 *       --mock DIR            use a local directory instead (tests)
 *       --mount-root DIR      mount at DIR/<volume name> (default ~/Mountoid)
 *       --mountpoint DIR      exact mount point
 *       --volname NAME        volume name (default: phone name)
 *       --fuse-backend B      macOS: fskit | kernel (default fskit)
 *       --minimal-opts        pass only the mandatory mount options
 *       --no-free-ptp         do not stop macOS' Image Capture agent
 *       --ttl SEC             folder refresh period (default 3)
 *       --staging DIR         where files being written are kept
 *       --unsent DIR          where files that could not be sent are saved
 *       --wait-unlock SEC     wait that long for the phone to be unlocked
 *       --volicon FILE        .icns icon of the volume (Finder, desktop)
 *       --serial SERIAL       USB serial number: never open another device
 *       -o OPTS               extra FUSE mount options
 *       --debug               FUSE debug output on stderr
 */
#define _GNU_SOURCE
#include "backend.h"
#include "events.h"
#include "fs.h"

#include <dirent.h>
#include <errno.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#ifndef MOUNTOID_VERSION
#define MOUNTOID_VERSION "0.1.0"
#endif

static void usage(void)
{
    fprintf(stderr,
            "mountoid-fs %s\n"
            "usage: mountoid-fs list\n"
            "       mountoid-fs mount [--device BUS:DEV | --mock DIR] [--mount-root DIR | --mountpoint DIR]\n"
            "                          [--volname NAME] [--fuse-backend fskit|kernel] [--minimal-opts]\n"
            "                          [--no-free-ptp] [--ttl SEC] [--staging DIR] [--unsent DIR]\n"
            "                          [--wait-unlock SEC] [--volicon FILE] [-o OPTS] [--debug]\n"
            "       mountoid-fs version\n",
            MOUNTOID_VERSION);
}

/* ------------------------------------------------------------------ */

static int cmd_list(void)
{
    events_init();   /* keep libmtp chatter out of the JSON */
#ifdef HAVE_LIBMTP
    bk_raw_device *devs = NULL;
    int n = 0;
    if (backend_mtp_list(&devs, &n) != 0) {
        ev("error", EV_S("message", "énumération USB impossible"), EV_END);
        return 1;
    }
    for (int i = 0; i < n; i++) {
        ev("device", EV_I("bus", devs[i].bus), EV_I("dev", devs[i].dev),
           EV_I("vendor_id", devs[i].vendor_id), EV_I("product_id", devs[i].product_id),
           EV_S("vendor", devs[i].vendor), EV_S("product", devs[i].product), EV_END);
    }
    free(devs);
    ev("list_done", EV_I("count", n), EV_END);
    return 0;
#else
    ev("list_done", EV_I("count", 0), EV_END);
    return 0;
#endif
}

/* ------------------------------------------------------------------ */

static void report_device(backend *bk)
{
    ev("device", EV_S("name", bk->display_name), EV_S("serial", bk->serial ? bk->serial : ""),
       EV_I("bus", bk->bus), EV_I("dev", bk->dev),
       EV_B("partial_read", bk->has_partial_read), EV_B("move", bk->can_move), EV_END);
}

static char *volume_name(const char *in)
{
    char buf[128];
    size_t n = 0;
    for (const char *p = in && *in ? in : "Android"; *p && n < sizeof(buf) - 1; p++) {
        char c = *p;
        if (c == '/' || c == ':' || c == '\n' || c == '\r' || c == '\t')
            c = '-';
        buf[n++] = c;
    }
    buf[n] = 0;
    /* Do not cut a UTF-8 sequence in half when trimming to 63 bytes. */
    if (n > 63) {
        n = 63;
        while (n > 0 && ((unsigned char)buf[n] & 0xC0) == 0x80)
            n--;
        buf[n] = 0;
    }
    while (n > 0 && (buf[n - 1] == ' ' || buf[n - 1] == '.'))
        buf[--n] = 0;
    char *s = buf;
    while (*s == ' ' || *s == '.')
        s++;
    return strdup(*s ? s : "Android");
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
    int r = (mkdir(p, 0755) == 0 || errno == EEXIST) ? 0 : -errno;
    free(p);
    return r;
}

static int dir_is_empty(const char *path)
{
    DIR *d = opendir(path);
    if (!d)
        return 0;
    struct dirent *de;
    int empty = 1;
    while ((de = readdir(d)))
        if (strcmp(de->d_name, ".") && strcmp(de->d_name, "..")) {
            empty = 0;
            break;
        }
    closedir(d);
    return empty;
}

static void rm_tree(const char *path)
{
    DIR *d = opendir(path);
    if (d) {
        struct dirent *de;
        while ((de = readdir(d))) {
            if (!strcmp(de->d_name, ".") || !strcmp(de->d_name, ".."))
                continue;
            char *p = NULL;
            if (asprintf(&p, "%s/%s", path, de->d_name) >= 0) {
                unlink(p);
                free(p);
            }
        }
        closedir(d);
    }
    rmdir(path);
}

/* Pick a free mount point "<root>/<name>", "<root>/<name> 2", ... */
static char *choose_mountpoint(const char *root, const char *name, int create)
{
    for (int i = 1; i < 100; i++) {
        char *p = NULL;
        if (i == 1) {
            if (asprintf(&p, "%s/%s", root, name) < 0)
                return NULL;
        } else if (asprintf(&p, "%s/%s %d", root, name, i) < 0) {
            return NULL;
        }
        struct stat st;
        if (lstat(p, &st) != 0) {
            if (!create || mkdir_p(p) == 0)
                return p;
        } else if (create && S_ISDIR(st.st_mode) && dir_is_empty(p)) {
            /* empty leftover folder: reuse it (not a mounted volume) */
            struct stat parent;
            char *dir = strdup(p);
            char *slash = strrchr(dir, '/');
            if (slash)
                *slash = 0;
            int same_dev = stat(dir, &parent) == 0 && parent.st_dev == st.st_dev;
            free(dir);
            if (same_dev)
                return p;
        }
        free(p);
    }
    return NULL;
}

static char *default_dir(const char *mac_suffix, const char *linux_suffix)
{
    const char *home = getenv("HOME");
    char *p = NULL;
    if (!home)
        home = "/tmp";
#ifdef __APPLE__
    (void)linux_suffix;
    if (asprintf(&p, "%s/%s", home, mac_suffix) < 0)
        return NULL;
#else
    (void)mac_suffix;
    if (asprintf(&p, "%s/%s", home, linux_suffix) < 0)
        return NULL;
#endif
    return p;
}

static void add_opt(char **opts, const char *o)
{
    char *n = NULL;
    if (*opts && **opts) {
        if (asprintf(&n, "%s,%s", *opts, o) < 0)
            return;
    } else {
        n = strdup(o);
    }
    free(*opts);
    *opts = n;
}

/* Mount options may not contain unescaped commas. */
static char *escape_opt_value(const char *v)
{
    size_t n = strlen(v);
    char *out = malloc(n * 2 + 1), *q = out;
    for (const char *p = v; *p; p++) {
        if (*p == ',' || *p == '\\')
            *q++ = '\\';
        *q++ = *p;
    }
    *q = 0;
    return out;
}

static int cmd_mount(int argc, char **argv)
{
    const char *device = NULL, *mock = NULL, *mount_root = NULL, *mountpoint = NULL;
    const char *volicon = NULL, *usb_serial = NULL;
    const char *volname_arg = NULL, *fuse_backend = NULL, *extra = NULL;
    const char *staging = NULL, *unsent = NULL;
    int minimal = 0, free_ptp = 1, ttl = 3, debug = 0, wait_unlock = 300;

    for (int i = 0; i < argc; i++) {
        const char *a = argv[i];
#define NEXT() (i + 1 < argc ? argv[++i] : (usage(), exit(64), (char *)0))
        if (!strcmp(a, "--device")) device = NEXT();
        else if (!strcmp(a, "--mock")) mock = NEXT();
        else if (!strcmp(a, "--volicon")) volicon = NEXT();
        else if (!strcmp(a, "--serial")) usb_serial = NEXT();
        else if (!strcmp(a, "--mount-root")) mount_root = NEXT();
        else if (!strcmp(a, "--mountpoint")) mountpoint = NEXT();
        else if (!strcmp(a, "--volname")) volname_arg = NEXT();
        else if (!strcmp(a, "--fuse-backend")) fuse_backend = NEXT();
        else if (!strcmp(a, "--minimal-opts")) minimal = 1;
        else if (!strcmp(a, "--no-free-ptp")) free_ptp = 0;
        else if (!strcmp(a, "--ttl")) ttl = atoi(NEXT());
        else if (!strcmp(a, "--staging")) staging = NEXT();
        else if (!strcmp(a, "--unsent")) unsent = NEXT();
        else if (!strcmp(a, "--wait-unlock")) wait_unlock = atoi(NEXT());
        else if (!strcmp(a, "-o")) extra = NEXT();
        else if (!strcmp(a, "--debug")) debug = 1;
        else {
            usage();
            return 64;
        }
#undef NEXT
    }
    (void)free_ptp;

    events_init();
    fprintf(stderr, "mountoid-fs %s\n", MOUNTOID_VERSION);
    pid_t parent = getppid();

    /* 1. Open the device. */
    backend *bk = NULL;
    char err[512] = "";
    if (mock) {
        bk = backend_mock_open(mock);
        if (!bk)
            snprintf(err, sizeof(err), "dossier de test invalide : %s", mock);
    } else {
#ifdef HAVE_LIBMTP
        int bus = -1, dev = -1;
        if (device && sscanf(device, "%d:%d", &bus, &dev) != 2) {
            usage();
            return 64;
        }
        bk = backend_mtp_open(bus, dev, -1, -1, usb_serial, free_ptp, err, sizeof(err));
#else
        (void)device;
        snprintf(err, sizeof(err), "compilé sans libmtp");
#endif
    }
    if (!bk) {
        ev("error", EV_S("message", err), EV_END);
        return 2;
    }
    report_device(bk);

    /* 2. Android hides its storage until the screen is unlocked and the
     *    user allowed file transfer: wait for it. Unlocking (or choosing
     *    "File transfer") makes many phones re-enumerate on USB: the old
     *    connection then stops answering and the phone must be reopened. */
    int locked_reported = 0, errors = 0, reopened = 0;
    if (bk->set_timeout)
        bk->set_timeout(bk, 4000);
    for (int waited = 0;; waited++) {
        bk_storage *s = NULL;
        int n = 0;
        int r = bk->get_storages(bk, &s, &n);
        bk_free_storages(s, n);
        if (r == 0 && n > 0)
            break;
        errors = r == -ETIMEDOUT ? errors + 1 : 0;
#ifdef HAVE_LIBMTP
        if (!mock && (bk->gone || errors >= 2) && reopened < 6) {
            int vid = bk->vendor_id, pid = bk->product_id, ob = bk->bus, od = bk->dev;
            logmsg("no answer from the phone while waiting (%s): reconnecting",
                   bk->gone ? "connection lost" : "timeouts");
            bk->gone = 1;               /* short timeout for CloseSession */
            bk->close(bk);
            usleep(1000000);
            bk = backend_mtp_open(ob, od, vid, pid, usb_serial, free_ptp, err, sizeof(err));
            reopened++;
            errors = 0;
            if (!bk) {
                ev("error", EV_S("message", "appareil débranché"), EV_END);
                return 3;
            }
            report_device(bk);
            if (bk->set_timeout)
                bk->set_timeout(bk, 4000);
            continue;
        }
#endif
        if (bk->gone || waited >= wait_unlock * 2) {
            ev("error", EV_S("message", bk->gone ? "appareil débranché"
                                                  : "stockage inaccessible : déverrouillez le téléphone"),
               EV_END);
            bk->close(bk);
            return bk->gone ? 3 : 4;
        }
        if (!locked_reported) {
            logmsg("waiting for the phone to be unlocked (no storage visible)");
            ev("locked", EV_END);
            locked_reported = 1;
        }
        if (parent != 1 && getppid() != parent) {   /* app gone */
            bk->close(bk);
            return 6;
        }
        usleep(500000);
    }

    if (bk->set_timeout)
        bk->set_timeout(bk, 0);

    /* 3. Volume name and mount point. */
    char *volname = volume_name(volname_arg ? volname_arg : bk->display_name);
    int fskit = 0;
#ifdef __APPLE__
    fskit = !fuse_backend || strcmp(fuse_backend, "kernel") != 0;
#else
    (void)fuse_backend;
#endif
    char *mp = NULL;
    int created_mp = 0;
    if (mountpoint) {
        mp = strdup(mountpoint);
        mkdir_p(mp);
    } else {
        char *root = mount_root ? strdup(mount_root) : NULL;
        if (!root)
            root = fskit ? strdup("/Volumes") : default_dir("Mountoid", "Mountoid");
        int in_volumes = strcmp(root, "/Volumes") == 0;
        if (!in_volumes)
            mkdir_p(root);
        /* FSKit creates mount points in /Volumes itself (as root). */
        mp = choose_mountpoint(root, volname, !in_volumes);
        created_mp = mp && !in_volumes;
        free(root);
    }
    if (!mp) {
        ev("error", EV_S("message", "point de montage introuvable"), EV_END);
        bk->close(bk);
        return 5;
    }
    /* The volume name must match the mount point: FSKit mounts a volume at
     * /Volumes/<volname>, so "Xiaomi 13 2" needs volname "Xiaomi 13 2". */
    {
        const char *base = strrchr(mp, '/');
        base = base ? base + 1 : mp;
        if (*base && strcmp(base, volname) != 0) {
            free(volname);
            volname = strdup(base);
        }
    }

    char *staging_dir = NULL;
    if (staging) {
        staging_dir = strdup(staging);
    } else {
        const char *tmp = getenv("TMPDIR");
        if (asprintf(&staging_dir, "%s/mountoid-%ld", tmp && *tmp ? tmp : "/tmp",
                     (long)getpid()) < 0)
            staging_dir = strdup("/tmp/mountoid");
    }
    mkdir_p(staging_dir);
    char *unsent_dir = unsent ? strdup(unsent)
                              : default_dir("Library/Application Support/Mountoid/Unsent",
                                            ".local/share/mountoid/unsent");

    /* 4. FUSE arguments. */
    char *opts = NULL;
    char *ev_vol = escape_opt_value(volname);
    char tmp[512];
#ifdef __APPLE__
    if (fskit) {
        add_opt(&opts, "backend=fskit");
        if (!minimal) {
            snprintf(tmp, sizeof(tmp), "volname=%s", ev_vol);
            add_opt(&opts, tmp);
            /* macFUSE >= 5.5 applies it to FSKit too (default 60 s: a
             * longer request drops the whole volume). */
            add_opt(&opts, "daemon_timeout=600");
        }
    } else {
        snprintf(tmp, sizeof(tmp), "volname=%s", ev_vol);
        add_opt(&opts, tmp);
        add_opt(&opts, "fsname=Mountoid");
        if (!minimal) {
            add_opt(&opts, "local");
            add_opt(&opts, "noappledouble");
            add_opt(&opts, "negative_vncache");
            add_opt(&opts, "daemon_timeout=600");
            add_opt(&opts, "iosize=1048576");
        }
    }
#else
    add_opt(&opts, "fsname=mountoid");
    add_opt(&opts, "subtype=mountoid");
    (void)tmp;
    (void)minimal;
#endif
    if (extra && *extra)
        add_opt(&opts, extra);
    free(ev_vol);

    char *fargv[8];
    int fargc = 0;
    fargv[fargc++] = "mountoid-fs";
    fargv[fargc++] = mp;
    fargv[fargc++] = "-f";
    if (debug)
        fargv[fargc++] = "-d";
    if (opts) {
        fargv[fargc++] = "-o";
        fargv[fargc++] = opts;
    }
    fargv[fargc] = NULL;

    logmsg("mounting at \"%s\" (%s, -o %s)", mp, fskit ? "fskit" : "kernel",
           opts ? opts : "");
    ev("mounting", EV_S("mountpoint", mp), EV_S("volname", volname),
       EV_S("backend", fskit ? "fskit" : "kernel"), EV_S("options", opts ? opts : ""), EV_END);

    fs_config cfg = {
        .bk = bk,
        .mountpoint = mp,
        .volname = volname,
        .staging_dir = staging_dir,
        .unsent_dir = unsent_dir,
        .ttl = ttl,
        .backlog_limit = 0,
        .volicon = volicon,
    };
    int r = fs_run(&cfg, fargc, fargv);

    fs_stats stats;
    fs_get_stats(&stats);
    if (!stats.mounted)
        ev("mount_failed", EV_S("mountpoint", mp), EV_I("status", r), EV_END);
    int gone = bk->gone;
    bk->close(bk);
    rm_tree(staging_dir);
    if (created_mp)
        rmdir(mp);
    ev("exit", EV_I("status", r), EV_I("uploaded", stats.uploaded),
       EV_I("failed", stats.failed), EV_B("device_gone", gone), EV_END);

    free(opts);
    free(mp);
    free(volname);
    free(staging_dir);
    free(unsent_dir);
    if (gone)
        return 3;
    return r == 0 ? 0 : 1;
}

int main(int argc, char **argv)
{
    if (argc < 2) {
        usage();
        return 64;
    }
    if (!strcmp(argv[1], "list"))
        return cmd_list();
    if (!strcmp(argv[1], "mount"))
        return cmd_mount(argc - 2, argv + 2);
    if (!strcmp(argv[1], "version") || !strcmp(argv[1], "--version")) {
        printf("%s\n", MOUNTOID_VERSION);
        return 0;
    }
    usage();
    return 64;
}
