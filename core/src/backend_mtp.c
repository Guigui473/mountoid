/*
 * Mountoid — SPDX-License-Identifier: GPL-3.0-or-later
 *
 * backend_mtp.c — real devices through libmtp.
 *
 * libmtp is not thread-safe; fs.c serialises every call with its device
 * lock. Devices are opened "uncached" so that folders are listed on demand
 * instead of walking the whole phone at mount time.
 */
#define _GNU_SOURCE
#include "backend.h"
#include "events.h"

#include <errno.h>
#include <fcntl.h>
#include <libmtp.h>
#include "config.h"   /* bundled libmtp: same struct layouts as ptp.c */
#include "ptp.h"
#include "device-flags.h"
#include "libusb-glue.h"   /* includes libusb.h */   /* set/get_usb_device_timeout */

/* Mountoid additions to the bundled libmtp (libusb1-glue.c). */
extern int libmtp_mountoid_no_usb_reset;
extern int libmtp_mountoid_unstick_first;
extern uint32_t libmtp_mountoid_clear_flags;
extern int libmtp_mountoid_patience_ms;
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

typedef struct {
    LIBMTP_mtpdevice_t *dev;
    int fast_disabled;      /* one-request listing refused by the device */
    int per_prop;           /* "all properties" refused: one property at a time */
    int default_timeout;    /* USB timeout libmtp chose for this device (ms) */
    int fast_mismatch;      /* times it disagreed with GetObjectHandles   */
} mtp_priv;

static pthread_once_t init_once = PTHREAD_ONCE_INIT;
static void do_init(void) { LIBMTP_Init(); }
static void mtp_init(void) { pthread_once(&init_once, do_init); }

static char *dup_or_null(const char *s) { return s && *s ? strdup(s) : NULL; }

/* Inspect and clear libmtp's error stack. Returns a negative errno and
 * flags the device as gone when the USB link is broken. */
static int take_error(backend *b, int fallback)
{
    mtp_priv *p = b->priv;
    LIBMTP_error_t *e = LIBMTP_Get_Errorstack(p->dev);
    int err = fallback;
    for (; e; e = e->next) {
        const char *t = e->error_text ? e->error_text : "";
        switch (e->errornumber) {
        case LIBMTP_ERROR_USB_LAYER:
        case LIBMTP_ERROR_NO_DEVICE_ATTACHED:
        case LIBMTP_ERROR_CONNECTING:
            b->gone = 1;
            err = -ENXIO;
            break;
        case LIBMTP_ERROR_STORAGE_FULL:
            err = -ENOSPC;
            break;
        case LIBMTP_ERROR_CANCELLED:
            err = -ECANCELED;
            break;
        default:
            break;
        }
        if (strstr(t, "error 02ff") || strstr(t, "error 02fe")) {
            /* PTP_ERROR_IO / PTP_ERROR_DATA_EXPECTED: link lost */
            b->gone = 1;
            err = -ENXIO;
        } else if (strstr(t, "error 2009") || strstr(t, "error 2013")) {
            if (err == fallback)
                err = -ENOENT;          /* Invalid_ObjectHandle / Store_Not_Available */
        } else if (strstr(t, "error 200c")) {
            err = -ENOSPC;              /* Store_Full */
        } else if (strstr(t, "error 200d") || strstr(t, "error 200e") ||
                   strstr(t, "error 200f")) {
            if (err == fallback)
                err = -EACCES;          /* read-only / access denied */
        }
        if (getenv("MOUNTOID_DEBUG"))
            fprintf(stderr, "libmtp: %s\n", t);
    }
    LIBMTP_Clear_Errorstack(p->dev);
    return err;
}

static void clear_errors(backend *b)
{
    mtp_priv *p = b->priv;
    LIBMTP_Clear_Errorstack(p->dev);
}

static uint32_t list_parent(uint32_t parent)
{
    return parent == BK_ROOT ? LIBMTP_FILES_AND_FOLDERS_ROOT : parent;
}

static void file_to_entry(const LIBMTP_file_t *f, bk_entry *e)
{
    e->id = f->item_id;
    e->storage = f->storage_id;
    e->parent = f->parent_id;
    e->name = strdup(f->filename ? f->filename : "(sans nom)");
    e->is_dir = f->filetype == LIBMTP_FILETYPE_FOLDER;
    e->size = e->is_dir ? 0 : f->filesize;
    e->mtime = f->modificationdate;
}

static int x_get_storages(backend *b, bk_storage **out, int *n)
{
    mtp_priv *p = b->priv;
    if (b->gone)
        return -ENXIO;
    clear_errors(b);
    /* Locked Android phones answer with no storage at all: that is "wait",
     * not an error. A phone that does not answer is another story. */
    PTPStorageIDs sids;
    memset(&sids, 0, sizeof(sids));
    uint16_t rc = ptp_getstorageids((PTPParams *)p->dev->params, &sids);
    uint32_t nsids = sids.len;
    free(sids.val);
    if (rc == PTP_ERROR_IO || rc == PTP_ERROR_TIMEOUT) {
        clear_errors(b);
        return -ETIMEDOUT;
    }
    if (rc == PTP_RC_OK && nsids == 0) {
        *out = calloc(1, sizeof(bk_storage));
        *n = 0;
        return 0;
    }
    int r = LIBMTP_Get_Storage(p->dev, LIBMTP_STORAGE_SORTBY_NOTSORTED);
    if (r < 0)
        return take_error(b, -EIO);
    int cnt = 0;
    for (LIBMTP_devicestorage_t *s = p->dev->storage; s; s = s->next)
        cnt++;
    bk_storage *v = calloc((size_t)(cnt ? cnt : 1), sizeof(*v));
    int i = 0;
    for (LIBMTP_devicestorage_t *s = p->dev->storage; s; s = s->next, i++) {
        v[i].id = s->id;
        v[i].description = strdup(s->StorageDescription && *s->StorageDescription
                                      ? s->StorageDescription
                                      : (s->VolumeIdentifier ? s->VolumeIdentifier : "Stockage"));
        v[i].capacity = s->MaxCapacity;
        v[i].free_bytes = s->FreeSpaceInBytes;
        v[i].read_only = s->AccessCapability != 0;
    }
    *out = v;
    *n = cnt;
    return 0;
}

/* MTP dates: "YYYYMMDDThhmmss[.s][Z|±hhmm]", phone local time. */
static time_t parse_mtp_date(const char *str)
{
    int Y, M, D, h = 0, m = 0, sec = 0;
    if (!str || sscanf(str, "%4d%2d%2dT%2d%2d%2d", &Y, &M, &D, &h, &m, &sec) < 3)
        return 0;
    struct tm tm;
    memset(&tm, 0, sizeof(tm));
    tm.tm_year = Y - 1900;
    tm.tm_mon = M - 1;
    tm.tm_mday = D;
    tm.tm_hour = h;
    tm.tm_min = m;
    tm.tm_sec = sec;
    tm.tm_isdst = -1;
    return mktime(&tm);
}

static int cmp_prop_handle(const void *a, const void *b)
{
    uint32_t x = ((const MTPObjectProp *)a)->ObjectHandle;
    uint32_t y = ((const MTPObjectProp *)b)->ObjectHandle;
    return x < y ? -1 : x > y;
}

static int cmp_u32(const void *a, const void *b)
{
    uint32_t x = *(const uint32_t *)a, y = *(const uint32_t *)b;
    return x < y ? -1 : x > y;
}

/* Whole folder at once: GetObjPropList(parent, all formats, all
 * properties, depth 1), or one such request per property (name, format,
 * size, date) when the phone refuses "all properties", as Android often
 * does. Per-object requests make Android open every photo to read its
 * EXIF data; on a camera folder this is 10x+ faster. The result is checked
 * against GetObjectHandles; any doubt -> slow path. */
static int list_fast(backend *b, uint32_t storage, uint32_t parent,
                     bk_entry **out, int *n)
{
    mtp_priv *p = b->priv;
    PTPParams *params = (PTPParams *)p->dev->params;
    if (p->fast_disabled || parent == BK_ROOT ||
        !ptp_operation_issupported(params, PTP_OC_MTP_GetObjPropList))
        return -ENOTSUP;

    MTPObjectProp *props = NULL;
    int nprops = 0;
    uint16_t rc = PTP_RC_OK;
    if (!p->per_prop) {
        rc = ptp_mtp_getobjectproplist_generic(params, parent, 0x00000000U,
                                               0xFFFFFFFFU, 0, 1, &props, &nprops);
        if (rc == PTP_ERROR_IO || rc == PTP_ERROR_TIMEOUT) {
            logmsg("folder listing in one request: no answer (0x%04x)", rc);
            LIBMTP_Clear_Errorstack(p->dev);
            return -EIO;
        }
        if (rc != PTP_RC_OK) {
            /* Android refuses "all properties" for many folders (0xA801:
             * it reuses the property set of the first file's format for
             * every file). One property at a time works. */
            logmsg("folder listing with all properties refused (0x%04x): "
                   "asking for each property instead", rc);
            LIBMTP_Clear_Errorstack(p->dev);
            p->per_prop = 1;
        }
    }
    if (p->per_prop) {
        static const uint16_t want[] = {
            PTP_OPC_ObjectFileName, PTP_OPC_ObjectFormat, PTP_OPC_ObjectSize,
            PTP_OPC_DateModified,
        };
        for (size_t k = 0; k < sizeof(want) / sizeof(want[0]); k++) {
            MTPObjectProp *part = NULL;
            int npart = 0;
            rc = ptp_mtp_getobjectproplist_generic(params, parent, 0x00000000U, want[k],
                                                   0, 1, &part, &npart);
            if (rc != PTP_RC_OK && want[k] == PTP_OPC_DateModified) {
                LIBMTP_Clear_Errorstack(p->dev);       /* dates are optional */
                continue;
            }
            if (rc != PTP_RC_OK) {
                logmsg("folder listing, property 0x%04x refused (0x%04x)%s", want[k], rc,
                       rc != PTP_ERROR_IO && rc != PTP_ERROR_TIMEOUT
                           ? ": one request per file from now on" : "");
                if (rc != PTP_ERROR_IO && rc != PTP_ERROR_TIMEOUT)
                    p->fast_disabled = 1;
                for (int i = 0; i < nprops; i++)
                    ptp_free_object_prop(&props[i]);
                free(props);
                LIBMTP_Clear_Errorstack(p->dev);
                return rc == PTP_ERROR_IO ? -EIO : -ENOTSUP;
            }
            if (npart > 0) {
                MTPObjectProp *all = realloc(props, sizeof(MTPObjectProp) * (size_t)(nprops + npart));
                if (!all) {
                    for (int i = 0; i < npart; i++)
                        ptp_free_object_prop(&part[i]);
                    free(part);
                    for (int i = 0; i < nprops; i++)
                        ptp_free_object_prop(&props[i]);
                    free(props);
                    return -ENOMEM;
                }
                props = all;
                memcpy(props + nprops, part, sizeof(MTPObjectProp) * (size_t)npart);
                nprops += npart;
            }
            free(part);                 /* values now belong to props */
        }
    }

    if (nprops > 0)
        qsort(props, (size_t)nprops, sizeof(MTPObjectProp), cmp_prop_handle);
    int groups = 0;
    for (int i = 0; i < nprops; i++)
        if (i == 0 || props[i].ObjectHandle != props[i - 1].ObjectHandle)
            groups++;
    bk_entry *v = calloc((size_t)(groups ? groups : 1), sizeof(*v));
    int cnt = 0, bad = 0;
    for (int i = 0; i < nprops;) {
        uint32_t h = props[i].ObjectHandle;
        bk_entry e = { .id = h, .storage = storage, .parent = parent };
        const char *fname = NULL, *altname = NULL;
        uint16_t format = 0;
        int got_format = 0, got_size = 0;
        int j = i;
        for (; j < nprops && props[j].ObjectHandle == h; j++) {
            MTPObjectProp *pr = &props[j];
            switch (pr->PropCode) {
            case PTP_OPC_StorageID:     e.storage = pr->Value.u32; break;
            case PTP_OPC_ParentObject:  e.parent = pr->Value.u32; break;
            case PTP_OPC_ObjectFormat:  format = pr->Value.u16; got_format = 1; break;
            case PTP_OPC_ObjectFileName: fname = pr->Value.str; break;
            case PTP_OPC_Name:          altname = pr->Value.str; break;
            case PTP_OPC_DateModified:  e.mtime = parse_mtp_date(pr->Value.str); break;
            case PTP_OPC_ObjectSize:
                e.size = pr->DataType == PTP_DTC_UINT64 ? pr->Value.u64 : pr->Value.u32;
                got_size = 1;
                break;
            default: break;
            }
        }
        i = j;
        if (h == parent)
            continue;                       /* some stacks include the folder */
        if (!fname)
            fname = altname;
        if (!fname || !*fname || !got_format || (e.parent != parent && e.parent != 0) ||
            (format != PTP_OFC_Association && !got_size)) {
            bad++;
            continue;
        }
        e.name = strdup(fname);
        e.is_dir = format == PTP_OFC_Association;
        if (e.is_dir)
            e.size = 0;
        v[cnt++] = e;
    }
    for (int i = 0; i < nprops; i++)
        ptp_free_object_prop(&props[i]);
    free(props);

    /* Cross-check with the plain handle list (one cheap request). */
    uint32_t *ids = NULL;
    int nids = LIBMTP_Get_Children(p->dev, storage, parent, &ids);
    int ok = !bad && nids == cnt;
    if (ok && cnt > 0) {
        uint32_t *got = malloc(sizeof(uint32_t) * (size_t)cnt);
        for (int i = 0; i < cnt; i++)
            got[i] = v[i].id;
        qsort(got, (size_t)cnt, sizeof(uint32_t), cmp_u32);
        qsort(ids, (size_t)nids, sizeof(uint32_t), cmp_u32);
        ok = memcmp(got, ids, sizeof(uint32_t) * (size_t)cnt) == 0;
        free(got);
    }
    free(ids);
    LIBMTP_Clear_Errorstack(p->dev);
    if (!ok) {
        logmsg("one-request listing disagrees with the file list (%d entries, %d handles, "
               "%d unusable)%s", cnt, nids, bad, p->fast_mismatch + 1 >= 2 ? ": disabled" : "");
        if (++p->fast_mismatch >= 2)
            p->fast_disabled = 1;
        bk_free_entries(v, cnt);
        return -ENOTSUP;
    }
    *out = v;
    *n = cnt;
    return 0;
}

/* One request per object, with progress reports. */
static int list_slow(backend *b, uint32_t storage, uint32_t parent,
                     bk_entry **out, int *n)
{
    mtp_priv *p = b->priv;
    uint32_t *ids = NULL;
    clear_errors(b);
    int cnt = LIBMTP_Get_Children(p->dev, storage, parent == BK_ROOT
                                  ? LIBMTP_FILES_AND_FOLDERS_ROOT : parent, &ids);
    if (cnt < 0) {
        free(ids);
        return take_error(b, -EIO);
    }
    bk_entry *v = calloc((size_t)(cnt ? cnt : 1), sizeof(*v));
    int m = 0, failed = 0;
    for (int i = 0; i < cnt; i++) {
        clear_errors(b);
        LIBMTP_file_t *f = LIBMTP_Get_Filemetadata(p->dev, ids[i]);
        if (f) {
            file_to_entry(f, &v[m]);
            v[m].storage = storage;
            m++;
            LIBMTP_destroy_file_t(f);
        } else if (take_error(b, -ENOENT) == -ENXIO) {
            bk_free_entries(v, m);
            free(ids);
            return -ENXIO;
        } else {
            /* No details for this one right now: a file already known
             * keeps what we knew instead of disappearing (name NULL =
             * known handle, see merge() in fs.c). */
            v[m].id = ids[i];
            v[m].storage = storage;
            v[m].parent = parent;
            m++;
            failed++;
        }
        if (b->list_progress && ((i & 63) == 0 || i + 1 == cnt))
            b->list_progress((uint64_t)i + 1, (uint64_t)cnt, b->list_progress_ctx);
    }
    free(ids);
    clear_errors(b);
    if (failed)
        logmsg("folder listing: no details for %d of %d items (kept as they were)", failed, cnt);
    *out = v;
    *n = m;
    return 0;
}

static int x_list(backend *b, uint32_t storage, uint32_t parent,
                  bk_entry **out, int *n)
{
    if (b->gone)
        return -ENXIO;
    int r = list_fast(b, storage, parent, out, n);
    b->last_list_fast = r == 0;
    if (r == 0 || b->gone)
        return b->gone ? -ENXIO : 0;
    return list_slow(b, storage, parent, out, n);
}

static int x_children(backend *b, uint32_t storage, uint32_t parent,
                      uint32_t **ids, int *n)
{
    mtp_priv *p = b->priv;
    if (b->gone)
        return -ENXIO;
    clear_errors(b);
    uint32_t *v = NULL;
    int cnt = LIBMTP_Get_Children(p->dev, storage, list_parent(parent), &v);
    if (cnt < 0) {
        free(v);
        return take_error(b, -EIO);
    }
    *ids = v;
    *n = cnt;
    return 0;
}

static int x_stat(backend *b, uint32_t id, bk_entry *out)
{
    mtp_priv *p = b->priv;
    if (b->gone)
        return -ENXIO;
    clear_errors(b);
    LIBMTP_file_t *f = LIBMTP_Get_Filemetadata(p->dev, id);
    if (!f)
        return take_error(b, -ENOENT);
    file_to_entry(f, out);
    LIBMTP_destroy_file_t(f);
    return 0;
}

static int x_read(backend *b, uint32_t id, uint64_t off, uint32_t len,
                  void *buf, uint32_t *got)
{
    mtp_priv *p = b->priv;
    uint32_t total = 0;
    if (b->gone)
        return -ENXIO;
    /* GetPartialObject may legitimately return fewer bytes than asked
     * (libmtp works around a Samsung bug that way): loop. */
    while (total < len) {
        unsigned char *data = NULL;
        unsigned int size = 0;
        clear_errors(b);
        if (LIBMTP_GetPartialObject(p->dev, id, off + total, len - total, &data, &size) != 0) {
            free(data);
            if (total > 0)
                break;
            return take_error(b, -EIO);
        }
        if (size == 0) {
            free(data);
            break;
        }
        if (size > len - total)
            size = len - total;
        memcpy((char *)buf + total, data, size);
        free(data);
        total += size;
    }
    *got = total;
    return 0;
}

static int x_download(backend *b, uint32_t id, int fd)
{
    mtp_priv *p = b->priv;
    if (b->gone)
        return -ENXIO;
    clear_errors(b);
    if (LIBMTP_Get_File_To_File_Descriptor(p->dev, id, fd, NULL, NULL) != 0)
        return take_error(b, -EIO);
    return 0;
}

typedef struct {
    bk_progress_fn fn;
    void *ctx;
} prog_ctx;

static int progress_trampoline(uint64_t sent, uint64_t total, void const *data)
{
    const prog_ctx *pc = data;
    if (pc && pc->fn)
        pc->fn(sent, total, pc->ctx);
    return 0;
}

static int x_upload(backend *b, int fd, uint64_t size, uint32_t storage,
                    uint32_t parent, const char *name, uint32_t *new_id,
                    bk_progress_fn progress, void *ctx)
{
    mtp_priv *p = b->priv;
    if (b->gone)
        return -ENXIO;
    if (lseek(fd, 0, SEEK_SET) < 0)
        return -errno;
    LIBMTP_file_t *f = LIBMTP_new_file_t();
    if (!f)
        return -ENOMEM;
    f->filename = strdup(name);
    f->filesize = size;
    /* Undefined object format (0x3000): never redirected to a "default
     * music/picture folder" by libmtp, accepted by every Android. */
    f->filetype = LIBMTP_FILETYPE_UNKNOWN;
    f->parent_id = parent;          /* BK_ROOT == 0xFFFFFFFF == MTP root */
    f->storage_id = storage;
    prog_ctx pc = { progress, ctx };
    clear_errors(b);
    int r = LIBMTP_Send_File_From_File_Descriptor(p->dev, fd, f, progress_trampoline, &pc);
    if (r != 0) {
        LIBMTP_destroy_file_t(f);
        return take_error(b, -EIO);
    }
    *new_id = f->item_id;
    LIBMTP_destroy_file_t(f);
    return 0;
}

static int x_mkdir(backend *b, uint32_t storage, uint32_t parent,
                   const char *name, uint32_t *new_id)
{
    mtp_priv *p = b->priv;
    if (b->gone)
        return -ENXIO;
    char *tmp = strdup(name);    /* libmtp may rewrite it in place */
    clear_errors(b);
    uint32_t id = LIBMTP_Create_Folder(p->dev, tmp, parent, storage);
    free(tmp);
    if (id == 0)
        return take_error(b, -EIO);
    *new_id = id;
    return 0;
}

static int x_remove(backend *b, uint32_t id)
{
    mtp_priv *p = b->priv;
    if (b->gone)
        return -ENXIO;
    clear_errors(b);
    if (LIBMTP_Delete_Object(p->dev, id) != 0)
        return take_error(b, -EIO);
    return 0;
}

static int x_rename(backend *b, uint32_t id, const char *new_name)
{
    mtp_priv *p = b->priv;
    if (b->gone)
        return -ENXIO;
    char *tmp = strdup(new_name);
    clear_errors(b);
    int r = LIBMTP_Set_Object_Filename(p->dev, id, tmp);
    free(tmp);
    if (r != 0)
        return take_error(b, -EIO);
    return 0;
}

static int x_move(backend *b, uint32_t id, uint32_t storage, uint32_t parent)
{
    mtp_priv *p = b->priv;
    if (b->gone)
        return -ENXIO;
    if (!b->can_move)
        return -ENOTSUP;
    clear_errors(b);
    /* The MTP spec uses 0 for "root" in MoveObject; some stacks expect
     * 0xFFFFFFFF as in SendObjectInfo. Try both. */
    if (parent == BK_ROOT) {
        if (LIBMTP_Move_Object(p->dev, id, storage, 0) == 0)
            return 0;
        if (b->gone || take_error(b, -EIO) == -ENXIO)
            return -ENXIO;
        clear_errors(b);
    }
    if (LIBMTP_Move_Object(p->dev, id, storage, parent) != 0)
        return take_error(b, -EIO);
    return 0;
}

/* USB timeout of every request (ms); 0 restores libmtp's choice (60 s
 * for Android). Short timeouts while waiting for the unlock: a phone that
 * re-enumerated does not answer on the old connection. */
static void x_set_timeout(backend *b, int ms)
{
    mtp_priv *p = b->priv;
    if (!p || !p->dev || !p->dev->usbinfo)
        return;
    set_usb_device_timeout((PTP_USB *)p->dev->usbinfo, ms > 0 ? ms : p->default_timeout);
}

static int x_begin_edit(backend *b, uint32_t id)
{
    mtp_priv *p = b->priv;
    if (b->gone)
        return -ENXIO;
    clear_errors(b);
    return LIBMTP_BeginEditObject(p->dev, id) == 0 ? 0 : take_error(b, -EIO);
}

static int x_send_part(backend *b, uint32_t id, uint64_t off, const void *buf, uint32_t len)
{
    mtp_priv *p = b->priv;
    if (b->gone)
        return -ENXIO;
    clear_errors(b);
    return LIBMTP_SendPartialObject(p->dev, id, off, (unsigned char *)buf, len) == 0
               ? 0 : take_error(b, -EIO);
}

static int x_end_edit(backend *b, uint32_t id)
{
    mtp_priv *p = b->priv;
    if (b->gone)
        return -ENXIO;
    clear_errors(b);
    return LIBMTP_EndEditObject(p->dev, id) == 0 ? 0 : take_error(b, -EIO);
}

static void x_close(backend *b)
{
    mtp_priv *p = b->priv;
    if (p && p->dev && b->gone)
        x_set_timeout(b, 1500);     /* CloseSession to a dead phone: do not wait */
    if (p && p->dev)
        LIBMTP_Release_Device(p->dev);
    free(p);
    free(b->display_name);
    free(b->serial);
    free(b);
}

int backend_mtp_list(bk_raw_device **out, int *n)
{
    LIBMTP_raw_device_t *raw = NULL;
    int cnt = 0;
    mtp_init();
    LIBMTP_error_number_t e = LIBMTP_Detect_Raw_Devices(&raw, &cnt);
    if (e == LIBMTP_ERROR_NO_DEVICE_ATTACHED) {
        *out = NULL;
        *n = 0;
        free(raw);
        return 0;
    }
    if (e != LIBMTP_ERROR_NONE) {
        free(raw);
        return -EIO;
    }
    bk_raw_device *v = calloc((size_t)(cnt ? cnt : 1), sizeof(*v));
    for (int i = 0; i < cnt; i++) {
        v[i].bus = (int)raw[i].bus_location;
        v[i].dev = raw[i].devnum;
        v[i].vendor_id = raw[i].device_entry.vendor_id;
        v[i].product_id = raw[i].device_entry.product_id;
        snprintf(v[i].vendor, sizeof(v[i].vendor), "%s",
                 raw[i].device_entry.vendor ? raw[i].device_entry.vendor : "");
        snprintf(v[i].product, sizeof(v[i].product), "%s",
                 raw[i].device_entry.product ? raw[i].device_entry.product : "");
    }
    free(raw);
    *out = v;
    *n = cnt;
    return 0;
}

/* macOS' Image Capture daemon (ptpcamerad) claims every PTP/MTP interface
 * as soon as a phone appears, and launchd starts it again on every USB
 * (re-)enumeration — including the reset libmtp performs when the first
 * OpenSession fails. While we connect, a thread keeps it dead; once our
 * claim succeeds the interface is ours exclusively and the thread stops. */
#ifdef __APPLE__
#include <libproc.h>
#include <signal.h>

static void kill_ptpcamerad(void)
{
    int bytes = proc_listpids(PROC_ALL_PIDS, 0, NULL, 0);
    if (bytes <= 0)
        return;
    pid_t *pids = malloc((size_t)bytes + 64 * sizeof(pid_t));
    if (!pids)
        return;
    bytes = proc_listpids(PROC_ALL_PIDS, 0, pids, bytes + 64 * (int)sizeof(pid_t));
    int n = bytes / (int)sizeof(pid_t);
    for (int i = 0; i < n; i++) {
        char name[64];
        if (pids[i] > 0 && proc_name(pids[i], name, sizeof(name)) > 0 &&
            strcmp(name, "ptpcamerad") == 0)
            kill(pids[i], SIGKILL);
    }
    free(pids);
}

static volatile int killer_running;

static void *killer_main(void *arg)
{
    (void)arg;
    while (killer_running) {
        kill_ptpcamerad();
        usleep(150000);
    }
    return NULL;
}
#endif

/* USB serial number of the device at bus:dev (string descriptor), or ""
 * if it cannot be read. Xiaomi uses the same vendor/product id for all
 * its phones and tablets: following "the same model" after a
 * re-enumeration could grab another device without this check. */
static void usb_serial_of(int bus, int dev, char *out, size_t outlen)
{
    static libusb_context *ctx;
    out[0] = 0;
    if (!ctx && libusb_init(&ctx) != 0) {
        ctx = NULL;
        return;
    }
    libusb_device **list = NULL;
    ssize_t cnt = libusb_get_device_list(ctx, &list);
    for (ssize_t i = 0; i < cnt; i++) {
        if (libusb_get_bus_number(list[i]) != bus || libusb_get_device_address(list[i]) != dev)
            continue;
        struct libusb_device_descriptor desc;
        libusb_device_handle *h = NULL;
        if (libusb_get_device_descriptor(list[i], &desc) == 0 && desc.iSerialNumber &&
            libusb_open(list[i], &h) == 0) {
            unsigned char buf[256];
            int k = libusb_get_string_descriptor_ascii(h, desc.iSerialNumber, buf, sizeof(buf));
            if (k > 0) {
                size_t m = (size_t)k < outlen - 1 ? (size_t)k : outlen - 1;
                memcpy(out, buf, m);
                out[m] = 0;
            }
            libusb_close(h);
        }
        break;
    }
    if (list)
        libusb_free_device_list(list, 1);
}

static int serial_matches(const char *want, int bus, int dev)
{
    if (!want || !*want)
        return 1;
    char got[256];
    usb_serial_of(bus, dev, got, sizeof(got));
    if (!*got)
        return 1;                       /* unreadable: do not block */
    if (strcmp(got, want) == 0)
        return 1;
    logmsg("%d:%d is another device (serial %s, expected %s): skipped", bus, dev, got, want);
    return 0;
}

backend *backend_mtp_open(int bus, int dev, int want_vid, int want_pid, const char *want_serial,
                          int free_ptp, char *err, size_t errlen)
{
    LIBMTP_mtpdevice_t *d = NULL;
    int vid = want_vid, pid = want_pid;   /* identity of the target, to follow it */
    int found_bus = bus, found_dev = dev;
    mtp_init();

#ifdef __APPLE__
    pthread_t killer;
    int killer_started = 0;
    if (free_ptp) {
        kill_ptpcamerad();
        killer_running = 1;
        killer_started = pthread_create(&killer, NULL, killer_main, NULL) == 0;
        usleep(200000);
    }
#else
    (void)free_ptp;
#endif

    for (int attempt = 0; attempt < 8 && !d; attempt++) {
        LIBMTP_raw_device_t *raw = NULL;
        int cnt = 0;
        LIBMTP_error_number_t e = LIBMTP_Detect_Raw_Devices(&raw, &cnt);
        if (e == LIBMTP_ERROR_NONE) {
            int pick = -1;
            for (int i = 0; i < cnt && pick < 0; i++)
                if ((bus < 0 || (int)raw[i].bus_location == bus) &&
                    (dev < 0 || raw[i].devnum == dev) &&
                    (vid < 0 || (raw[i].device_entry.vendor_id == vid &&
                                 raw[i].device_entry.product_id == pid)) &&
                    serial_matches(want_serial, (int)raw[i].bus_location, raw[i].devnum))
                    pick = i;
            /* A re-enumerated phone gets a new address on macOS: follow it
             * by vendor/product id and serial number. */
            for (int i = 0; i < cnt && pick < 0 && vid >= 0; i++)
                if (raw[i].device_entry.vendor_id == vid &&
                    raw[i].device_entry.product_id == pid &&
                    serial_matches(want_serial, (int)raw[i].bus_location, raw[i].devnum))
                    pick = i;
            if (pick >= 0) {
                vid = raw[pick].device_entry.vendor_id;
                pid = raw[pick].device_entry.product_id;
                found_bus = (int)raw[pick].bus_location;
                found_dev = raw[pick].devnum;
#ifdef __APPLE__
                /* No USB reset on macOS: it re-enumerates the phone (new
                 * address, Image Capture grabs it again) and does not
                 * restart Android's MTP responder. No kernel driver
                 * detach either: it needs root and never works. */
                libmtp_mountoid_clear_flags =
                    DEVICE_FLAG_FORCE_RESET_ON_CLOSE | DEVICE_FLAG_UNLOAD_DRIVER;
                raw[pick].device_entry.device_flags &= ~libmtp_mountoid_clear_flags;
                libmtp_mountoid_no_usb_reset = 1;
                /* Image Capture was killed: it may have left a transaction
                 * half done, recover the phone before talking to it. */
                libmtp_mountoid_unstick_first = free_ptp;
                /* Let a busy or slow phone answer: up to 40 s on the first
                 * attempts, 15 s later. */
                libmtp_mountoid_patience_ms = attempt < 2 ? 40000 : 15000;
#endif
                logmsg("opening %d:%d (attempt %d)", found_bus, found_dev, attempt + 1);
                d = LIBMTP_Open_Raw_Device_Uncached(&raw[pick]);
            }
        }
        free(raw);
        if (!d)
            usleep(500000 + attempt * 250000);
    }

#ifdef __APPLE__
    if (killer_started) {
        killer_running = 0;
        pthread_join(killer, NULL);
    }
#endif

    if (d)
        logmsg("opened %d:%d", found_bus, found_dev);
    if (!d) {
        snprintf(err, errlen, "impossible d'ouvrir l'appareil MTP %d:%d "
                 "(déverrouillé ? « Transfert de fichiers » choisi ? "
                 "autre application qui l'utilise ?)", bus, dev);
        return NULL;
    }

    backend *b = calloc(1, sizeof(*b));
    mtp_priv *p = calloc(1, sizeof(*p));
    p->dev = d;
    b->priv = p;
    b->kind = "mtp";
    b->bus = found_bus;
    b->dev = found_dev;
    b->vendor_id = vid;
    b->product_id = pid;
    if (d->usbinfo)
        get_usb_device_timeout((PTP_USB *)d->usbinfo, &p->default_timeout);

    char *friendly = LIBMTP_Get_Friendlyname(d);
    char *model = LIBMTP_Get_Modelname(d);
    char *maker = LIBMTP_Get_Manufacturername(d);
    if (friendly && *friendly) {
        b->display_name = strdup(friendly);
    } else if (model && *model) {
        if (maker && *maker && !strcasestr(model, maker)) {
            if (asprintf(&b->display_name, "%s %s", maker, model) < 0)
                b->display_name = NULL;
        } else {
            b->display_name = strdup(model);
        }
    }
    if (!b->display_name)
        b->display_name = strdup("Android");
    free(friendly);
    free(model);
    free(maker);
    char *serial = LIBMTP_Get_Serialnumber(d);
    b->serial = dup_or_null(serial);
    free(serial);
    LIBMTP_Clear_Errorstack(d);

    b->has_partial_read = LIBMTP_Check_Capability(d, LIBMTP_DEVICECAP_GetPartialObject) != 0;
    b->can_move = LIBMTP_Check_Capability(d, LIBMTP_DEVICECAP_MoveObject) != 0;

    b->get_storages = x_get_storages;
    b->list = x_list;
    b->children = x_children;
    b->stat = x_stat;
    b->read = x_read;
    b->download = x_download;
    b->upload = x_upload;
    b->mkdir = x_mkdir;
    b->remove = x_remove;
    b->rename = x_rename;
    b->move = x_move;
    b->close = x_close;
    b->set_timeout = x_set_timeout;
    PTPParams *pp = (PTPParams *)d->params;
    if (ptp_operation_issupported(pp, PTP_OC_ANDROID_BeginEditObject) &&
        ptp_operation_issupported(pp, PTP_OC_ANDROID_SendPartialObject) &&
        ptp_operation_issupported(pp, PTP_OC_ANDROID_EndEditObject)) {
        b->begin_edit = x_begin_edit;
        b->send_part = x_send_part;
        b->end_edit = x_end_edit;
    }
    return b;
}
