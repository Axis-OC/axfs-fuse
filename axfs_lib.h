/*
 * axfs_lib.h — AxisOS AXFS v2 Filesystem Library
 *
 * Reusable header for any consumer: FUSE drivers, CLI tools,
 * kernel-mode drivers, fsck utilities, etc.
 *
 * I/O is abstracted via axfs_io_t function pointers.
 * Thread safety is the caller's responsibility.
 *
 * Requires: ctemplates.h v2
 */

#ifndef AXFS_LIB_H
#define AXFS_LIB_H

#include "ctemplates.h"
#include <stdint.h>
#include <string.h>
#include <time.h>
#include <errno.h>

/* ================================================================
 * FORMAT CONSTANTS
 * ================================================================ */

#define AXFS_MAGIC          "AXF2"
#define AXFS_VERSION        2
#define AXFS_INODE_SIZE     80
#define AXFS_DIRENT_SIZE    32
#define AXFS_NAME_MAX       27
#define AXFS_ROOT_INODE     1
#define AXFS_MAX_INODE_EXT  13
#define AXFS_MAX_INLINE     52
#define AXFS_IBMP_SECTOR    2
#define AXFS_MAX_PATH       512
#define AXFS_RDB_MAX_PARTS  16

#define AXFS_TYPE_FREE  0
#define AXFS_TYPE_FILE  1
#define AXFS_TYPE_DIR   2
#define AXFS_TYPE_LINK  3

#define AXFS_FLAG_INLINE    0x01
#define AXFS_FLAG_CHECKSUM  0x04

/* ================================================================
 * CACHE TUNING
 *
 * AXFS_INODE_CACHE_SIZE — number of inodes kept in the LRU cache.
 *     64 is enough for typical filesystem tree walking patterns
 *     without consuming excessive memory for the FUSE driver.
 *
 * AXFS_PATH_KEY_MAX — maximum path length that will be cached
 *     in the path resolution HashMap.  Paths longer than this
 *     are resolved but not cached (they still work, just uncached).
 * ================================================================ */

#define AXFS_INODE_CACHE_SIZE   64
#define AXFS_PATH_KEY_MAX       128

/* ================================================================
 * BIG-ENDIAN HELPERS
 * ================================================================ */

static inline uint16_t axfs_be16(const uint8_t *p) {
    return (uint16_t)((p[0] << 8) | p[1]);
}

static inline uint32_t axfs_be32(const uint8_t *p) {
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
           ((uint32_t)p[2] << 8)  |  (uint32_t)p[3];
}

static inline void axfs_put16(uint8_t *p, uint16_t v) {
    p[0] = (uint8_t)(v >> 8);
    p[1] = (uint8_t)(v);
}

static inline void axfs_put32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)(v >> 24);
    p[1] = (uint8_t)(v >> 16);
    p[2] = (uint8_t)(v >> 8);
    p[3] = (uint8_t)(v);
}

/* ================================================================
 * ON-DISK STRUCTURES
 * ================================================================ */

typedef struct {
    uint16_t sector_size;
    uint16_t max_inodes;
    uint16_t max_blocks;
    uint16_t free_inodes;
    uint16_t free_blocks;
    uint16_t data_start;
    uint16_t itable_start;
    uint16_t bbmp_start;
    uint8_t  bbmp_sectors;
    uint32_t total_sectors;
    uint32_t ctime;
    uint32_t mtime;
    uint32_t generation;
    uint16_t flags;
    char     label[17];
} axfs_super_t;

typedef struct {
    uint16_t start;
    uint16_t count;
} axfs_extent_t;

typedef struct {
    uint16_t      itype;
    uint16_t      mode;
    uint16_t      uid;
    uint16_t      gid;
    uint16_t      links;
    uint32_t      size;
    uint32_t      ctime;
    uint32_t      mtime;
    uint8_t       flags;
    uint8_t       n_extents;
    axfs_extent_t extents[AXFS_MAX_INODE_EXT];
    uint8_t       inline_data[AXFS_MAX_INLINE];
    uint16_t      indirect;
} axfs_inode_t;

typedef struct {
    uint16_t inode;
    uint8_t  itype;
    uint8_t  name_len;
    char     name[28];
} axfs_dirent_t;

/* RDB scan result */
typedef struct {
    uint64_t byte_offset;
    char     label[32];
    uint32_t size_sectors;
} axfs_partition_info_t;

/* ================================================================
 * CTEMPLATES INSTANTIATIONS
 *
 * Vec(uint16_t)       — block number lists (replaces fixed arrays)
 * Vec(axfs_dirent_t)  — directory listing results
 *
 * AxfsPathKey         — fixed-length string key for the path cache
 *                       (value-semantic, no lifetime issues)
 *
 * LRU(uint16_t, axfs_inode_t) — inode cache with O(1) eviction
 *
 * HashMap(AxfsPathKey, uint16_t) — path resolution cache
 * ================================================================ */

DEFINE_VEC(uint16_t)
DEFINE_VEC(axfs_dirent_t)

/* Path key for value-semantic HashMap usage.
 * ct_hash_cstr is already declared in ctemplates.h at this point,
 * so the generated ct_hash_AxfsPathKey can reference it.          */
DEFINE_FIXED_STRING(AxfsPathKey, AXFS_PATH_KEY_MAX)

/* LRU inode cache.
 * ct_hash_u16 / ct_eq_u16 are declared in ctemplates.h v2.       */
DEFINE_LRU(uint16_t, axfs_inode_t, ct_hash_u16, ct_eq_u16)

/* Path→inode resolution cache */
DEFINE_HASHMAP(AxfsPathKey, uint16_t, ct_hash_AxfsPathKey, ct_eq_AxfsPathKey)

/* ================================================================
 * CACHE STATISTICS
 *
 * Returned by axfs_cache_stats().  Useful for performance tuning
 * and diagnostic output (e.g. the FUSE driver's fsync callback
 * or a `df --cache` style command).
 * ================================================================ */

typedef struct {
    size_t inode_hits;       /* LRU inode cache hits since mount       */
    size_t inode_misses;     /* LRU inode cache misses since mount     */
    size_t inode_entries;    /* current number of cached inodes        */
    size_t inode_capacity;   /* maximum inode cache capacity           */
    size_t path_hits;        /* path cache hits since mount            */
    size_t path_misses;      /* path cache misses since mount          */
    size_t path_entries;     /* current number of cached path→inode    */
} axfs_cache_stats_t;

/* ================================================================
 * I/O BACKEND INTERFACE
 *
 *
 * Sector numbers are ABSOLUTE (0-indexed from start of device).
 * The library adds partition offset internally.
 * ================================================================ */

typedef struct {
    /** Read one sector.  Returns 0 on success. */
    int (*read)(void *ctx, uint32_t abs_sector, void *buf);

    /** Write one sector.  Returns 0 on success. */
    int (*write)(void *ctx, uint32_t abs_sector, const void *buf);

    uint16_t sector_size;
    uint32_t total_sectors;
    void    *ctx;
} axfs_io_t;

/* ================================================================
 * VOLUME HANDLE
 *
 * Holds the mounted state of one AXFS partition.
 * Created by axfs_mount(), destroyed by axfs_unmount().
 *
 * The inode_cache is an LRU cache of recently-read inodes.
 * axfs_read_inode checks it before going to disk.
 * axfs_write_inode invalidates the corresponding cache entry.
 *
 * The path_cache maps resolved path strings to inode numbers.
 * axfs_resolve checks it before walking the directory tree.
 * axfs_dir_add / axfs_dir_remove clear the entire path_cache
 * (since any directory mutation could invalidate any cached path).
 * ================================================================ */

typedef struct {
    axfs_io_t   *io;
    uint32_t     part_offset;   /* Partition start in sectors         */
    int          dirty;         /* Metadata modified since last flush */
    axfs_super_t sb;            /* Parsed superblock                  */
    uint16_t     ips;           /* Inodes per sector                  */
    uint16_t     dpb;           /* Directory entries per block         */
    uint16_t     ppb;           /* Extent pairs per indirect block    */
    uint8_t     *ibmp;          /* Inode bitmap (heap)                */
    uint32_t     ibmp_size;
    uint8_t     *bbmp;          /* Block bitmap (heap)                */
    uint32_t     bbmp_size;

    /* ---- Caches ---- */
    LRU_uint16_t_axfs_inode_t        inode_cache;       /* LRU inode cache */
    HashMap_AxfsPathKey_uint16_t     path_cache;        /* path→inode      */
    size_t                           path_cache_hits;   /* hit counter     */
    size_t                           path_cache_misses; /* miss counter    */
} axfs_volume_t;

/* ================================================================
 * LIFECYCLE
 * ================================================================ */

/** Mount an AXFS partition.  part_offset_sectors is 0-indexed. */
axfs_volume_t *axfs_mount(axfs_io_t *io, uint32_t part_offset_sectors);

/** Flush dirty metadata and free resources. */
void axfs_unmount(axfs_volume_t *vol);

/** Flush bitmaps and superblock to disk (idempotent if clean). */
void axfs_flush(axfs_volume_t *vol);

/** Get superblock (read-only view). */
const axfs_super_t *axfs_get_super(const axfs_volume_t *vol);

/* ================================================================
 * CACHE MANAGEMENT
 * ================================================================ */

/** Get hit/miss statistics for inode and path caches. */
axfs_cache_stats_t axfs_cache_stats(const axfs_volume_t *vol);

/** Clear all caches.  Forces subsequent reads to go to disk.
 *  Useful after external modifications to the disk image.    */
void axfs_invalidate_caches(axfs_volume_t *vol);

/* ================================================================
 * INODE OPERATIONS
 * ================================================================ */

int axfs_read_inode(axfs_volume_t *vol, uint16_t ino, axfs_inode_t *out);
int axfs_write_inode(axfs_volume_t *vol, uint16_t ino, const axfs_inode_t *in);

/** Get all data block numbers for an inode.  Caller frees the Vec. */
Vec_uint16_t axfs_get_blocks(axfs_volume_t *vol, const axfs_inode_t *in);

/** Free all data blocks owned by an inode. */
void axfs_free_blocks(axfs_volume_t *vol, const axfs_inode_t *in);

/* ================================================================
 * BITMAP / ALLOCATION
 * ================================================================ */

int  axfs_alloc_inode(axfs_volume_t *vol);
void axfs_free_inode(axfs_volume_t *vol, uint16_t ino);
int  axfs_alloc_block(axfs_volume_t *vol);
void axfs_free_block(axfs_volume_t *vol, uint16_t blk);

/* ================================================================
 * PATH RESOLUTION
 * ================================================================ */

int axfs_resolve(axfs_volume_t *vol, const char *path, uint16_t *out_ino);

int axfs_resolve_parent(axfs_volume_t *vol, const char *path,
                        uint16_t *parent_ino, const char **base_name);

/* ================================================================
 * DIRECTORY OPERATIONS
 * ================================================================ */

/** Look up a name in a directory.  Returns 0 on success. */
int axfs_dir_lookup(axfs_volume_t *vol, uint16_t dir_ino,
                    const char *name, uint16_t *out_ino);

/** List all entries in a directory.  Caller frees the Vec. */
Vec_axfs_dirent_t axfs_dir_list(axfs_volume_t *vol, uint16_t dir_ino);

/** Add an entry to a directory. */
int axfs_dir_add(axfs_volume_t *vol, uint16_t dir_ino,
                 uint16_t child_ino, uint8_t child_type,
                 const char *name);

/** Remove a named entry from a directory. */
int axfs_dir_remove(axfs_volume_t *vol, uint16_t dir_ino,
                    const char *name);

/* ================================================================
 * FILE DATA I/O
 * ================================================================ */

/** Read data from an inode's content.  Returns bytes read or <0. */
int axfs_read_data(axfs_volume_t *vol, const axfs_inode_t *in,
                   void *out, size_t size, uint64_t offset);

/** Replace an inode's entire content.  Handles inline/extent. */
int axfs_write_data(axfs_volume_t *vol, uint16_t ino,
                    const void *data, uint32_t size);

/* ================================================================
 * HIGH-LEVEL FILE OPERATIONS
 * ================================================================ */

int axfs_create(axfs_volume_t *vol, const char *path);
int axfs_unlink(axfs_volume_t *vol, const char *path);
int axfs_mkdir(axfs_volume_t *vol, const char *path);
int axfs_rmdir(axfs_volume_t *vol, const char *path);
int axfs_rename(axfs_volume_t *vol, const char *from, const char *to);
int axfs_truncate(axfs_volume_t *vol, const char *path, uint32_t new_size);
int axfs_stat(axfs_volume_t *vol, const char *path, axfs_inode_t *out);

/* ================================================================
 * RDB PARTITION SCANNING
 *
 * Scans raw disk data (not a mounted volume) for AXFS partitions
 * in an Amiga RDB table.  Also detects bare superblocks.
 * ================================================================ */

int axfs_scan_partitions(const void *disk, size_t disk_size,
                         uint16_t sector_size,
                         axfs_partition_info_t *out, int max_parts);

/* ================================================================
 * SUPERBLOCK PARSING (for pre-mount validation)
 * ================================================================ */

int axfs_parse_super(const uint8_t *raw, axfs_super_t *out);

#endif /* AXFS_LIB_H */