/*
 * axfs_fuse.c — AxisOS AXFS v2 Multi-Partition FUSE Driver
 *
 * Uses axfs_lib.h for all filesystem logic.
 * Handles OC GZIP-compressed disk images transparently.
 * Auto-discovers all AXFS partitions from RDB and assigns
 * free drive letters (Windows) or /tmp mount points (Linux).
 *
 * Build (MSVC + WinFsp):
 *   cl /std:c11 /Zc:preprocessor /O2 axfs_fuse.c
 *       /I"C:\Program Files (x86)\WinFsp\inc\fuse"
 *       /link /LIBPATH:"C:\Program Files (x86)\WinFsp\lib" winfsp-x64.lib
 *
 * Build (Linux):
 *   gcc -std=c99 -O2 -o axfs_mount axfs_fuse.c $(pkg-config fuse --cflags --libs) -lpthread
 *
 * Usage:
 *   axfs_mount drive.bin                          # mount all AXFS partitions
 *   axfs_mount drive.bin Z:                       # mount first AXFS on Z:
 *   axfs_mount drive.bin 42 Z:                    # mount partition at sector 42
 */

#define FUSE_USE_VERSION 26

/* ================================================================
 * PLATFORM ABSTRACTION
 * ================================================================ */

#ifdef _WIN32
  #include <fuse.h>
  #include <windows.h>

  typedef CRITICAL_SECTION axfs_mutex_t;
  #define MTX_INIT(m)    InitializeCriticalSection(&(m))
  #define MTX_LOCK(m)    EnterCriticalSection(&(m))
  #define MTX_UNLOCK(m)  LeaveCriticalSection(&(m))
  #define MTX_DESTROY(m) DeleteCriticalSection(&(m))

  typedef HANDLE               axfs_thread_t;
  #define THREAD_INVALID       NULL
#else
  #define _FILE_OFFSET_BITS 64
  #include <fuse.h>
  #include <pthread.h>
  #include <unistd.h>
  #include <sys/stat.h>

  typedef pthread_mutex_t axfs_mutex_t;
  #define MTX_INIT(m)    pthread_mutex_init(&(m), NULL)
  #define MTX_LOCK(m)    pthread_mutex_lock(&(m))
  #define MTX_UNLOCK(m)  pthread_mutex_unlock(&(m))
  #define MTX_DESTROY(m) pthread_mutex_destroy(&(m))

  typedef pthread_t             axfs_thread_t;
  #define THREAD_INVALID        0
#endif

#include "axfs_lib.h"
#include <stdio.h>

/* ================================================================
 * GLOBAL SHARED STATE
 *
 * The entire disk image lives in one memory buffer.  All mounted
 * partitions share it.  GZIP packing/unpacking wraps the whole
 * buffer at load and save time.
 * ================================================================ */

static uint8_t     *g_disk          = NULL;
static size_t       g_disk_size     = 0;
static char         g_image_path[1024];
static int          g_is_gzip       = 0;
static int          g_active_mounts = 0;
static axfs_mutex_t g_save_lock;

/* ================================================================
 * MEMORY-BACKED I/O BACKEND
 *
 * Implements axfs_io_t for the in-memory disk image.
 * Sector numbers are absolute (0-indexed).
 * ================================================================ */

typedef struct {
    uint8_t *disk;
    size_t   disk_size;
    uint16_t sector_size;
} mem_io_ctx_t;

static int mem_io_read(void *ctx, uint32_t sector, void *buf) {
    mem_io_ctx_t *m = (mem_io_ctx_t *)ctx;
    uint64_t off = (uint64_t)sector * m->sector_size;
    if (off + m->sector_size > m->disk_size) return -EIO;
    memcpy(buf, m->disk + off, m->sector_size);
    return 0;
}

static int mem_io_write(void *ctx, uint32_t sector, const void *buf) {
    mem_io_ctx_t *m = (mem_io_ctx_t *)ctx;
    uint64_t off = (uint64_t)sector * m->sector_size;
    if (off + m->sector_size > m->disk_size) return -EIO;
    memcpy(m->disk + off, buf, m->sector_size);
    return 0;
}

/* The single shared I/O context — all volumes point here */
static mem_io_ctx_t g_mem_io_ctx;
static axfs_io_t    g_axfs_io;

static void init_mem_io(uint8_t *disk, size_t size, uint16_t ss) {
    g_mem_io_ctx.disk        = disk;
    g_mem_io_ctx.disk_size   = size;
    g_mem_io_ctx.sector_size = ss;

    g_axfs_io.read          = mem_io_read;
    g_axfs_io.write         = mem_io_write;
    g_axfs_io.sector_size   = ss;
    g_axfs_io.total_sectors = (uint32_t)(size / ss);
    g_axfs_io.ctx           = &g_mem_io_ctx;
}

/* ================================================================
 * PER-FUSE-MOUNT CONTEXT
 *
 * Each FUSE mount gets one of these as private_data.
 * Contains the axfs_volume_t plus a mutex for thread safety.
 * ================================================================ */

typedef struct {
    axfs_volume_t *vol;
    axfs_mutex_t   lock;
    int            index;         /* Partition index for messages  */
    char           mount_point[256];
    char           vol_label_opt[128];
#ifdef _WIN32
    char           fsname_opt[64];
#endif
} fuse_mount_t;

static inline fuse_mount_t *get_mount(void) {
    return (fuse_mount_t *)fuse_get_context()->private_data;
}

/* ================================================================
 * FILE I/O HELPERS
 * ================================================================ */

static uint8_t *read_file_raw(const char *path, size_t *out_size) {
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;

    fseek(f, 0, SEEK_END);
    long sz = ftell(f);
    if (sz <= 0) { fclose(f); return NULL; }
    fseek(f, 0, SEEK_SET);

    uint8_t *buf = (uint8_t *)malloc((size_t)sz);
    if (!buf) { fclose(f); return NULL; }

    if (fread(buf, 1, (size_t)sz, f) != (size_t)sz) {
        free(buf);
        fclose(f);
        return NULL;
    }
    fclose(f);
    *out_size = (size_t)sz;
    return buf;
}

static int write_file_raw(const char *path, const uint8_t *data, size_t sz) {
    FILE *f = fopen(path, "wb");
    if (!f) return -1;
    size_t written = fwrite(data, 1, sz, f);
    fclose(f);
    return (written == sz) ? 0 : -1;
}

static int check_gzip(const uint8_t *data, size_t sz) {
    return sz >= 2 && data[0] == 0x1F && data[1] == 0x8B;
}

/* ================================================================
 * GZIP HELPERS
 *
 * Windows: PowerShell System.IO.Compression (zero native deps).
 * Linux:   gzip/gunzip CLI.
 *
 * Called only at startup and shutdown — not performance-critical.
 * The GZIP logic is isolated here to keep axfs_lib.h transport-
 * agnostic.
 * ================================================================ */

#ifdef _WIN32

static void ps_escape(const char *in, char *out, size_t cap) {
    size_t j = 0;
    for (size_t i = 0; in[i] && j + 2 < cap; i++) {
        if (in[i] == '\'') {
            out[j++] = '\'';
            out[j++] = '\'';
        } else {
            out[j++] = in[i];
        }
    }
    out[j] = '\0';
}

static uint8_t *gzip_decompress(const char *gz_path, size_t *out_size) {
    char tmp_dir[MAX_PATH], tmp_raw[MAX_PATH];
    char esc_in[2048], esc_out[2048];
    char cmd[4096];

    GetTempPathA(MAX_PATH, tmp_dir);
    GetTempFileNameA(tmp_dir, "axr", 0, tmp_raw);
    ps_escape(gz_path, esc_in, sizeof(esc_in));
    ps_escape(tmp_raw, esc_out, sizeof(esc_out));

    snprintf(cmd, sizeof(cmd),
        "powershell.exe -NoProfile -NonInteractive -Command \""
        "$ErrorActionPreference='Stop';"
        "Add-Type -AN System.IO.Compression;"
        "$i=[IO.File]::OpenRead('%s');"
        "$g=[IO.Compression.GZipStream]::new($i,"
            "[IO.Compression.CompressionMode]::Decompress);"
        "$o=[IO.File]::Create('%s');"
        "$b=New-Object byte[] 65536;"
        "do{$n=$g.Read($b,0,65536);"
            "if($n-gt 0){$o.Write($b,0,$n)}}while($n-gt 0);"
        "$o.Dispose();$g.Dispose();$i.Dispose()\"",
        esc_in, esc_out);

    fprintf(stderr, "[axfs] Decompressing GZIP via PowerShell...\n");
    int rc = system(cmd);
    if (rc != 0) {
        fprintf(stderr, "[axfs] PowerShell decompression FAILED (rc=%d)\n", rc);
        DeleteFileA(tmp_raw);
        return NULL;
    }

    uint8_t *data = read_file_raw(tmp_raw, out_size);
    DeleteFileA(tmp_raw);
    if (data)
        fprintf(stderr, "[axfs] Decompressed: %zu bytes\n", *out_size);
    return data;
}

static int gzip_compress(const uint8_t *data, size_t sz, const char *out_path) {
    char tmp_dir[MAX_PATH], tmp_raw[MAX_PATH];
    char esc_raw[2048], esc_out_path[2048];
    char cmd[4096];

    GetTempPathA(MAX_PATH, tmp_dir);
    GetTempFileNameA(tmp_dir, "axw", 0, tmp_raw);
    if (write_file_raw(tmp_raw, data, sz) != 0) {
        DeleteFileA(tmp_raw);
        return -1;
    }

    ps_escape(tmp_raw, esc_raw, sizeof(esc_raw));
    ps_escape(out_path, esc_out_path, sizeof(esc_out_path));

    snprintf(cmd, sizeof(cmd),
        "powershell.exe -NoProfile -NonInteractive -Command \""
        "$ErrorActionPreference='Stop';"
        "Add-Type -AN System.IO.Compression;"
        "$i=[IO.File]::OpenRead('%s');"
        "$o=[IO.File]::Create('%s');"
        "$g=[IO.Compression.GZipStream]::new($o,"
            "[IO.Compression.CompressionMode]::Compress);"
        "$i.CopyTo($g);"
        "$g.Dispose();$o.Dispose();$i.Dispose()\"",
        esc_raw, esc_out_path);

    fprintf(stderr, "[axfs] Compressing GZIP via PowerShell...\n");
    int rc = system(cmd);
    DeleteFileA(tmp_raw);
    return rc;
}

#else /* Linux */

static uint8_t *gzip_decompress(const char *gz_path, size_t *out_size) {
    char tmp[] = "/tmp/axfs_raw_XXXXXX";
    int fd = mkstemp(tmp);
    if (fd < 0) return NULL;
    close(fd);

    char cmd[2048];
    snprintf(cmd, sizeof(cmd), "gunzip -c '%s' > '%s'", gz_path, tmp);
    if (system(cmd) != 0) { unlink(tmp); return NULL; }

    uint8_t *data = read_file_raw(tmp, out_size);
    unlink(tmp);
    return data;
}

static int gzip_compress(const uint8_t *data, size_t sz, const char *out_path) {
    char tmp[] = "/tmp/axfs_raw_XXXXXX";
    int fd = mkstemp(tmp);
    if (fd < 0) return -1;
    close(fd);

    if (write_file_raw(tmp, data, sz) != 0) { unlink(tmp); return -1; }

    char cmd[2048];
    snprintf(cmd, sizeof(cmd), "gzip -c '%s' > '%s'", tmp, out_path);
    int rc = system(cmd);
    unlink(tmp);
    return rc;
}

#endif

/* ================================================================
 * IMAGE SAVE  (called when last partition unmounts)
 * ================================================================ */

static void save_image(void) {
    fprintf(stderr, "[axfs] Saving to %s (%s)...\n",
            g_image_path, g_is_gzip ? "GZIP" : "raw");

    if (g_is_gzip) {
        if (gzip_compress(g_disk, g_disk_size, g_image_path) != 0)
            fprintf(stderr, "[axfs] WARNING: GZIP compression failed!\n");
        else
            fprintf(stderr, "[axfs] Saved (GZIP, %zu bytes uncompressed)\n",
                    g_disk_size);
    } else {
        if (write_file_raw(g_image_path, g_disk, g_disk_size) != 0)
            fprintf(stderr, "[axfs] WARNING: Write failed!\n");
        else
            fprintf(stderr, "[axfs] Saved (%zu bytes)\n", g_disk_size);
    }
}

/* ================================================================
 * FREE DRIVE LETTER / MOUNT POINT PICKER
 * ================================================================ */

#ifdef _WIN32

static int find_free_drive_letters(char *letters, int max_count) {
    DWORD used = GetLogicalDrives();
    int found = 0;
    /* Search Z: down to D: */
    for (int i = 25; i >= 3 && found < max_count; i--) {
        if (!(used & (1u << i)))
            letters[found++] = (char)('A' + i);
    }
    return found;
}

#else

static void make_mount_point(char *buf, size_t sz, int idx, const char *label) {
    char safe[32];
    strncpy(safe, label, 31);
    safe[31] = '\0';
    for (char *p = safe; *p; p++) {
        if (*p == '/' || *p == '\\' || *p == ' ') *p = '_';
    }
    snprintf(buf, sz, "/tmp/axfs_%d_%s", idx, safe);
    mkdir(buf, 0755);
}

#endif

/* ================================================================
 * FUSE CALLBACKS
 *
 * Each callback:
 *   1. Retrieves fuse_mount_t from FUSE context
 *   2. Locks the per-volume mutex
 *   3. Delegates to axfs_lib.h functions
 *   4. Unlocks and returns
 * ================================================================ */

static int f_getattr(const char *path, struct fuse_stat *st) {
    fuse_mount_t *fm = get_mount();
    MTX_LOCK(fm->lock);
    memset(st, 0, sizeof(*st));

    axfs_inode_t in;
    int rc = axfs_stat(fm->vol, path, &in);
    if (rc) { MTX_UNLOCK(fm->lock); return rc; }

    st->st_size  = in.size;
    st->st_nlink = in.links;
    st->st_ctim.tv_sec = in.ctime;
    st->st_mtim.tv_sec = in.mtime;
    st->st_atim.tv_sec = in.mtime;

    /*
     * Report the FUSE caller's uid/gid as the file owner.
     *
     * AXFS stores uid=0/gid=0 (meaningless on Windows).  If we
     * report those, WinFsp sees "file owned by UID 0, caller is
     * not UID 0" and blocks writes/deletes with ACCESS_DENIED.
     *
     * By reporting the caller's own uid/gid, WinFsp sees
     * "caller owns the file" and permits all operations.
     */
    {
        struct fuse_context *fctx = fuse_get_context();
        st->st_uid = fctx->uid;
        st->st_gid = fctx->gid;
    }

    if (in.itype == AXFS_TYPE_DIR) {
        /*
         * 0040777 (drwxrwxrwx) instead of 0040755.
         *
         * 0755 means group/others get read+execute but NOT write.
         * WinFsp translates "no write" to "deny delete children",
         * which blocks file deletion inside the directory.
         */
        st->st_mode  = 0040777;
        st->st_nlink = 2;
    } else if (in.itype == AXFS_TYPE_FILE) {
        /*
         * 0100666 (-rw-rw-rw-) instead of 0100644.
         *
         * 0644 means group/others get read-only.  WinFsp maps
         * this to a read-only DACL → no write, no delete.
         */
        st->st_mode = 0100666;
    } else {
        rc = -ENOENT;
    }

    MTX_UNLOCK(fm->lock);
    return rc;
}

static int f_readdir(const char *path, void *buf, fuse_fill_dir_t filler,
                     fuse_off_t offset, struct fuse_file_info *fi) {
    (void)offset; (void)fi;
    fuse_mount_t *fm = get_mount();
    MTX_LOCK(fm->lock);

    uint16_t ino;
    int rc = axfs_resolve(fm->vol, path, &ino);
    if (rc) { MTX_UNLOCK(fm->lock); return rc; }

    filler(buf, ".",  NULL, 0);
    filler(buf, "..", NULL, 0);

    Vec_axfs_dirent_t entries = axfs_dir_list(fm->vol, ino);
    axfs_dirent_t *de;
    VEC_FOREACH(de, &entries) {
        if (strcmp(de->name, ".") != 0 && strcmp(de->name, "..") != 0)
            filler(buf, de->name, NULL, 0);
    }
    Vec_axfs_dirent_t_free(&entries);

    MTX_UNLOCK(fm->lock);
    return 0;
}

static int f_open(const char *path, struct fuse_file_info *fi) {
    (void)fi;
    fuse_mount_t *fm = get_mount();
    MTX_LOCK(fm->lock);

    uint16_t ino;
    int rc = axfs_resolve(fm->vol, path, &ino);

    MTX_UNLOCK(fm->lock);
    return rc;
}

static int f_read(const char *path, char *buf, size_t size,
                  fuse_off_t offset, struct fuse_file_info *fi) {
    (void)fi;
    fuse_mount_t *fm = get_mount();
    MTX_LOCK(fm->lock);

    axfs_inode_t in;
    int rc = axfs_stat(fm->vol, path, &in);
    if (rc) { MTX_UNLOCK(fm->lock); return rc; }

    int n = axfs_read_data(fm->vol, &in, buf, size, (uint64_t)offset);

    MTX_UNLOCK(fm->lock);
    return n;
}

static int f_write(const char *path, const char *buf, size_t size,
                   fuse_off_t offset, struct fuse_file_info *fi) {
    (void)fi;
    fuse_mount_t *fm = get_mount();
    MTX_LOCK(fm->lock);

    axfs_inode_t in;
    uint16_t ino;
    int rc = axfs_resolve(fm->vol, path, &ino);
    if (rc) { MTX_UNLOCK(fm->lock); return rc; }

    rc = axfs_read_inode(fm->vol, ino, &in);
    if (rc) { MTX_UNLOCK(fm->lock); return rc; }

    /* Compute new file size */
    uint32_t new_size = in.size;
    if (offset + size > new_size)
        new_size = (uint32_t)(offset + size);

    /* Read existing data, apply write, rewrite */
    char *tmp = calloc(1, new_size);
    if (!tmp) { MTX_UNLOCK(fm->lock); return -ENOMEM; }

    axfs_read_data(fm->vol, &in, tmp, in.size, 0);
    memcpy(tmp + offset, buf, size);
    rc = axfs_write_data(fm->vol, ino, tmp, new_size);
    free(tmp);

    MTX_UNLOCK(fm->lock);
    return rc == 0 ? (int)size : rc;
}

static int f_truncate(const char *path, fuse_off_t size) {
    fuse_mount_t *fm = get_mount();
    MTX_LOCK(fm->lock);

    int rc = axfs_truncate(fm->vol, path, (uint32_t)size);

    MTX_UNLOCK(fm->lock);
    return rc;
}

static int f_create(const char *path, fuse_mode_t mode,
                    struct fuse_file_info *fi) {
    (void)mode; (void)fi;
    fuse_mount_t *fm = get_mount();
    MTX_LOCK(fm->lock);

    int rc = axfs_create(fm->vol, path);
    if (rc == 0) axfs_flush(fm->vol);

    MTX_UNLOCK(fm->lock);
    return rc;
}

static int f_unlink(const char *path) {
    fuse_mount_t *fm = get_mount();
    MTX_LOCK(fm->lock);

    int rc = axfs_unlink(fm->vol, path);
    if (rc == 0) axfs_flush(fm->vol);

    MTX_UNLOCK(fm->lock);
    return rc;
}

static int f_mkdir(const char *path, fuse_mode_t mode) {
    (void)mode;
    fuse_mount_t *fm = get_mount();
    MTX_LOCK(fm->lock);

    int rc = axfs_mkdir(fm->vol, path);
    if (rc == 0) axfs_flush(fm->vol);

    MTX_UNLOCK(fm->lock);
    return rc;
}

static int f_rmdir(const char *path) {
    fuse_mount_t *fm = get_mount();
    MTX_LOCK(fm->lock);

    int rc = axfs_rmdir(fm->vol, path);
    if (rc == 0) axfs_flush(fm->vol);

    MTX_UNLOCK(fm->lock);
    return rc;
}

static int f_rename(const char *from, const char *to) {
    fuse_mount_t *fm = get_mount();
    MTX_LOCK(fm->lock);

    int rc = axfs_rename(fm->vol, from, to);
    if (rc == 0) axfs_flush(fm->vol);

    MTX_UNLOCK(fm->lock);
    return rc;
}

static int f_statfs(const char *path, struct fuse_statvfs *st) {
    (void)path;
    fuse_mount_t *fm = get_mount();
    MTX_LOCK(fm->lock);
    memset(st, 0, sizeof(*st));

    const axfs_super_t *sb = axfs_get_super(fm->vol);
    st->f_bsize   = sb->sector_size;
    st->f_frsize  = sb->sector_size;
    st->f_blocks  = sb->max_blocks;
    st->f_bfree   = sb->free_blocks;
    st->f_bavail  = sb->free_blocks;
    st->f_files   = sb->max_inodes;
    st->f_ffree   = sb->free_inodes;
    st->f_namemax = AXFS_NAME_MAX;

    MTX_UNLOCK(fm->lock);
    return 0;
}

static int f_flush(const char *path, struct fuse_file_info *fi) {
    (void)path; (void)fi;
    /* Data lives in memory — nothing to flush per-handle */
    return 0;
}

static int f_fsync(const char *path, int datasync,
                   struct fuse_file_info *fi) {
    (void)path; (void)datasync; (void)fi;
    fuse_mount_t *fm = get_mount();
    MTX_LOCK(fm->lock);
    axfs_flush(fm->vol);
    MTX_UNLOCK(fm->lock);
    return 0;
}

static int f_utimens(const char *path, const struct fuse_timespec tv[2]) {
    fuse_mount_t *fm = get_mount();
    MTX_LOCK(fm->lock);

    uint16_t ino;
    int rc = axfs_resolve(fm->vol, path, &ino);
    if (rc == 0) {
        axfs_inode_t in;
        rc = axfs_read_inode(fm->vol, ino, &in);
        if (rc == 0) {
            if (tv) {
                in.mtime = (uint32_t)tv[1].tv_sec;
            } else {
                in.mtime = (uint32_t)time(NULL);
            }
            axfs_write_inode(fm->vol, ino, &in);
        }
    }

    MTX_UNLOCK(fm->lock);
    return rc;
}

static int f_chmod(const char *path, fuse_mode_t mode) {
    fuse_mount_t *fm = get_mount();
    MTX_LOCK(fm->lock);

    uint16_t ino;
    int rc = axfs_resolve(fm->vol, path, &ino);
    if (rc == 0) {
        axfs_inode_t in;
        rc = axfs_read_inode(fm->vol, ino, &in);
        if (rc == 0) {
            in.mode = (uint16_t)(mode & 0x1FF);
            axfs_write_inode(fm->vol, ino, &in);
        }
    }

    MTX_UNLOCK(fm->lock);
    return rc;
}

static int f_chown(const char *path, fuse_uid_t uid, fuse_gid_t gid) {
    fuse_mount_t *fm = get_mount();
    MTX_LOCK(fm->lock);

    uint16_t ino;
    int rc = axfs_resolve(fm->vol, path, &ino);
    if (rc == 0) {
        axfs_inode_t in;
        rc = axfs_read_inode(fm->vol, ino, &in);
        if (rc == 0) {
            if ((int)uid != -1) in.uid = (uint16_t)uid;
            if ((int)gid != -1) in.gid = (uint16_t)gid;
            axfs_write_inode(fm->vol, ino, &in);
        }
    }

    MTX_UNLOCK(fm->lock);
    return rc;
}

/**
 * FUSE destroy callback.
 *
 * Called when this mount point is being unmounted.
 * Flushes the volume, then decrements the global mount counter.
 * When the last partition unmounts, saves the shared image to disk
 * (re-compressing with GZIP if the original was compressed).
 */
static void f_destroy(void *private_data) {
    fuse_mount_t *fm = (fuse_mount_t *)private_data;

    /* Flush this partition's dirty metadata */
    MTX_LOCK(fm->lock);
    axfs_flush(fm->vol);
    MTX_UNLOCK(fm->lock);

    /* Track global mount count — save on last unmount */
    MTX_LOCK(g_save_lock);
    g_active_mounts--;
    fprintf(stderr, "[axfs] Partition #%d unmounted (\"%s\" on %s, %d remaining)\n",
            fm->index,
            axfs_get_super(fm->vol)->label,
            fm->mount_point,
            g_active_mounts);

    if (g_active_mounts <= 0) {
        save_image();
        fprintf(stderr, "[axfs] All partitions unmounted. Changes saved.\n");
    }
    MTX_UNLOCK(g_save_lock);

    /* Cleanup volume */
    axfs_unmount(fm->vol);
    fm->vol = NULL;
    MTX_DESTROY(fm->lock);
}

/* ================================================================
 * FUSE OPERATIONS TABLE
 * ================================================================ */

static struct fuse_operations g_fuse_ops = {
    .getattr  = f_getattr,
    .readdir  = f_readdir,
    .open     = f_open,
    .read     = f_read,
    .write    = f_write,
    .truncate = f_truncate,
    .create   = f_create,
    .unlink   = f_unlink,
    .mkdir    = f_mkdir,
    .rmdir    = f_rmdir,
    .rename   = f_rename,
    .statfs   = f_statfs,
    .flush    = f_flush,
    .fsync    = f_fsync,
    .chmod    = f_chmod,
    .chown    = f_chown,
    .destroy  = f_destroy,
#if FUSE_USE_VERSION >= 26
    .utimens  = f_utimens,
#endif
};

/* ================================================================
 * PER-PARTITION MOUNT THREAD
 *
 * Each partition runs fuse_main() on its own thread.  fuse_main()
 * blocks until the user unmounts (Ctrl+C, fusermount -u, etc.).
 * ================================================================ */

static void mount_one(fuse_mount_t *fm) {
    char *fuse_argv[] = {
        (char *)"axfs_fuse",
        fm->mount_point,
        (char *)"-f",          /* foreground (required for threading) */
        (char *)"-s",          /* single-threaded FUSE dispatch       */
        (char *)"-o", fm->vol_label_opt,
#ifdef _WIN32
        (char *)"-o", fm->fsname_opt,
        /*
         * Tell WinFsp to report all files as owned by the
         * mounting user and to not mask any permissions.
         *
         * uid=-1  → all files appear owned by the current user
         * gid=-1  → all files appear in the current user's group
         * umask=0 → don't strip any permission bits from st_mode
         *
         * Without this, WinFsp runs its own ACL check BEFORE
         * calling the FUSE callbacks and blocks writes/deletes
         * if the UID doesn't match.
         */
        (char *)"-o", (char *)"uid=-1,gid=-1,umask=0",
#endif
        NULL
    };

    int fuse_argc = 0;
    while (fuse_argv[fuse_argc]) fuse_argc++;

    const axfs_super_t *sb = axfs_get_super(fm->vol);
    fprintf(stderr, "[axfs] Mount #%d: \"%s\" on %s  "
            "(%u sectors, %uB/sec, %u/%u inodes, %u/%u blocks)\n",
            fm->index, sb->label, fm->mount_point,
            sb->total_sectors, sb->sector_size,
            sb->free_inodes, sb->max_inodes,
            sb->free_blocks, sb->max_blocks);

    fuse_main(fuse_argc, fuse_argv, &g_fuse_ops, fm);

#ifndef _WIN32
    /* Clean up auto-created mount point directory on Linux */
    rmdir(fm->mount_point);
#endif
}

#ifdef _WIN32
static DWORD WINAPI thread_func(LPVOID arg) {
    mount_one((fuse_mount_t *)arg);
    return 0;
}
#else
static void *thread_func(void *arg) {
    mount_one((fuse_mount_t *)arg);
    return NULL;
}
#endif

/* ================================================================
 * USAGE BANNER
 * ================================================================ */

static void print_usage(const char *prog) {
    fprintf(stderr,
        "AxisOS AXFS v2 FUSE Driver — Multi-Partition (OC GZIP-aware)\n"
        "\n"
        "Usage:\n"
        "  %s <disk.bin>                         Mount ALL AXFS partitions\n"
        "  %s <disk.bin> <mount_point>           Mount first AXFS partition\n"
        "  %s <disk.bin> <sector_off> <mount>    Mount specific partition\n"
        "\n"
        "Auto mode assigns free drive letters (Windows) or /tmp dirs (Linux).\n"
        "Transparently handles GZIP-compressed OpenComputers drive images.\n"
        "Scans Amiga RDB partition tables for AXFS v2 (fsType=0x41584632).\n"
        "\n"
        "Press Ctrl+C to save all changes and unmount.\n",
        prog, prog, prog);
}

/* ================================================================
 * MAIN
 * ================================================================ */

int main(int argc, char *argv[]) {
    if (argc < 2 || argc > 4) {
        print_usage(argv[0]);
        return 1;
    }

    const char *img_path   = argv[1];
    const char *user_mount = NULL;
    uint64_t    user_sector_off = 0;
    int         auto_mode  = 1;

    if (argc == 3) {
        user_mount = argv[2];
        auto_mode  = 0;
    } else if (argc == 4) {
        user_sector_off = (uint64_t)atoll(argv[2]);
        user_mount      = argv[3];
        auto_mode       = 0;
    }

    /* ────────────────────────────────────────────────────────────
     * 1.  Load entire image into memory
     * ──────────────────────────────────────────────────────────── */

    size_t raw_size;
    uint8_t *raw = read_file_raw(img_path, &raw_size);
    if (!raw) {
        fprintf(stderr, "[axfs] Error: cannot read '%s'\n", img_path);
        return 1;
    }
    fprintf(stderr, "[axfs] Read %zu bytes from %s\n", raw_size, img_path);

    strncpy(g_image_path, img_path, sizeof(g_image_path) - 1);
    MTX_INIT(g_save_lock);

    /* ────────────────────────────────────────────────────────────
     * 2.  GZIP decompression (if needed)
     * ──────────────────────────────────────────────────────────── */

    if (check_gzip(raw, raw_size)) {
        fprintf(stderr, "[axfs] Detected GZIP-compressed OC drive\n");
        g_is_gzip = 1;
        free(raw);
        g_disk = gzip_decompress(img_path, &g_disk_size);
        if (!g_disk) {
            fprintf(stderr,
                "[axfs] Error: GZIP decompression failed.\n"
#ifdef _WIN32
                "       Make sure PowerShell is available.\n"
#endif
            );
            return 1;
        }
    } else {
        fprintf(stderr, "[axfs] Raw (uncompressed) image\n");
        g_is_gzip   = 0;
        g_disk      = raw;
        g_disk_size = raw_size;
    }

    fprintf(stderr, "[axfs] Disk: %zu bytes (%zu sectors @ 512B)\n",
            g_disk_size, g_disk_size / 512);

    /* ────────────────────────────────────────────────────────────
     * 3.  Initialize memory-backed I/O backend
     * ──────────────────────────────────────────────────────────── */

    uint16_t ss = 512;
    init_mem_io(g_disk, g_disk_size, ss);

    /* ────────────────────────────────────────────────────────────
     * 4.  Discover AXFS partitions
     * ──────────────────────────────────────────────────────────── */

    axfs_partition_info_t parts[AXFS_RDB_MAX_PARTS];
    int num_parts = 0;

    if (auto_mode) {
        num_parts = axfs_scan_partitions(
            g_disk, g_disk_size, ss, parts, AXFS_RDB_MAX_PARTS);

        if (num_parts == 0) {
            fprintf(stderr, "[axfs] No AXFS partitions found in image.\n");
            free(g_disk);
            return 1;
        }

        fprintf(stderr, "[axfs] Discovered %d AXFS partition(s):\n", num_parts);
        for (int i = 0; i < num_parts; i++) {
            fprintf(stderr, "[axfs]   #%d: offset=0x%llx (%llu sectors)  label=\"%s\"\n",
                    i,
                    (unsigned long long)parts[i].byte_offset,
                    (unsigned long long)(parts[i].byte_offset / ss),
                    parts[i].label);
        }
    } else {
        /* Single partition: user-specified or auto-detect first */
        if (argc == 4) {
            parts[0].byte_offset  = user_sector_off * ss;
            parts[0].size_sectors = 0;
            snprintf(parts[0].label, 32, "AXFS");
        } else {
            int n = axfs_scan_partitions(g_disk, g_disk_size, ss, parts, 1);
            if (n == 0) {
                fprintf(stderr, "[axfs] No AXFS found, trying offset 0...\n");
                parts[0].byte_offset  = 0;
                parts[0].size_sectors = 0;
                snprintf(parts[0].label, 32, "AXFS");
            }
        }
        num_parts = 1;
    }

    /* ────────────────────────────────────────────────────────────
     * 5.  Allocate per-partition mount contexts
     * ──────────────────────────────────────────────────────────── */

    fuse_mount_t *mounts = calloc(num_parts, sizeof(fuse_mount_t));
    if (!mounts) {
        fprintf(stderr, "[axfs] Error: out of memory for mount contexts\n");
        free(g_disk);
        return 1;
    }

    /* ────────────────────────────────────────────────────────────
     * 6.  Assign mount points
     * ──────────────────────────────────────────────────────────── */

    if (auto_mode) {
#ifdef _WIN32
        char letters[AXFS_RDB_MAX_PARTS];
        int n_free = find_free_drive_letters(letters, num_parts);
        if (n_free < num_parts) {
            fprintf(stderr,
                "[axfs] Warning: only %d free drive letters for %d partitions\n",
                n_free, num_parts);
            num_parts = n_free;
        }
        for (int i = 0; i < num_parts; i++)
            snprintf(mounts[i].mount_point, sizeof(mounts[i].mount_point),
                     "%c:", letters[i]);
#else
        for (int i = 0; i < num_parts; i++)
            make_mount_point(mounts[i].mount_point,
                             sizeof(mounts[i].mount_point),
                             i, parts[i].label);
#endif
    } else {
        strncpy(mounts[0].mount_point, user_mount,
                sizeof(mounts[0].mount_point) - 1);
    }

    /* ────────────────────────────────────────────────────────────
     * 7.  Mount each partition — validate superblock + load bitmaps
     * ──────────────────────────────────────────────────────────── */

    int valid_count = 0;

    for (int i = 0; i < num_parts; i++) {
        uint32_t sect_off = (uint32_t)(parts[i].byte_offset / ss);

        axfs_volume_t *vol = axfs_mount(&g_axfs_io, sect_off);
        if (!vol) {
            fprintf(stderr, "[axfs] Partition #%d: mount FAILED (bad superblock?)\n", i);
            continue;
        }

        mounts[i].vol   = vol;
        mounts[i].index = i;
        MTX_INIT(mounts[i].lock);

        const axfs_super_t *sb = axfs_get_super(vol);
        snprintf(mounts[i].vol_label_opt, sizeof(mounts[i].vol_label_opt),
                 "volname=AXFS [%s]", sb->label);
#ifdef _WIN32
        snprintf(mounts[i].fsname_opt, sizeof(mounts[i].fsname_opt),
                 "FileSystemName=AXFS");
#endif
        valid_count++;
    }

    if (valid_count == 0) {
        fprintf(stderr, "[axfs] No valid partitions to mount.\n");
        free(mounts);
        free(g_disk);
        return 1;
    }

    g_active_mounts = valid_count;

    /* ────────────────────────────────────────────────────────────
     * 8.  If only one partition, run FUSE on main thread.
     *     If multiple, spawn threads for each.
     * ──────────────────────────────────────────────────────────── */

    if (valid_count == 1) {
        /* Find the single valid mount */
        for (int i = 0; i < num_parts; i++) {
            if (mounts[i].vol) {
                fprintf(stderr, "[axfs] Mounting (single partition, Ctrl+C to unmount)\n");
                mount_one(&mounts[i]);
                break;
            }
        }
    } else {
        fprintf(stderr, "[axfs] Mounting %d partitions on separate threads "
                        "(Ctrl+C to unmount all)\n", valid_count);

        axfs_thread_t *threads = calloc(num_parts, sizeof(axfs_thread_t));

        for (int i = 0; i < num_parts; i++) {
            if (!mounts[i].vol) continue;

#ifdef _WIN32
            threads[i] = CreateThread(NULL, 0, thread_func, &mounts[i], 0, NULL);
            if (!threads[i])
                fprintf(stderr, "[axfs] Warning: thread creation failed for #%d\n", i);
#else
            if (pthread_create(&threads[i], NULL, thread_func, &mounts[i]) != 0)
                fprintf(stderr, "[axfs] Warning: thread creation failed for #%d\n", i);
#endif
        }

        /* Wait for all threads to finish (all mounts unmounted) */
        for (int i = 0; i < num_parts; i++) {
            if (!mounts[i].vol) continue;
#ifdef _WIN32
            if (threads[i]) {
                WaitForSingleObject(threads[i], INFINITE);
                CloseHandle(threads[i]);
            }
#else
            if (threads[i])
                pthread_join(threads[i], NULL);
#endif
        }

        free(threads);
    }

    /* ────────────────────────────────────────────────────────────
     * 9.  Cleanup
     * ──────────────────────────────────────────────────────────── */

    free(mounts);
    free(g_disk);
    MTX_DESTROY(g_save_lock);

    return 0;
}