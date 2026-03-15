/*
 * axfs_lib.c — AXFS v2 library implementation
 *
 * v2 changes:
 *   - LRU inode cache: axfs_read_inode checks cache first.
 *     axfs_write_inode invalidates the cache entry after writing.
 *   - Path cache: axfs_resolve caches path→inode mappings.
 *     axfs_dir_add / axfs_dir_remove clear the path cache
 *     (mirrors the Lua v3 _dirtyMeta() pattern).
 *   - CT_TRY_INT used in high-level ops (before any allocations,
 *     so no cleanup is needed on early return).
 *   - Manual free() used throughout for MSVC compatibility.
 */
#include "axfs_lib.h"
#include <stdio.h>

/* ================================================================
 * INTERNAL HELPERS — cache invalidation
 *
 * Called after any directory structure mutation (dir_add, dir_remove).
 * Clears the path cache because any directory change could invalidate
 * any cached path→inode mapping.
 *
 * The inode cache is NOT cleared here — only specific entries are
 * invalidated when axfs_write_inode is called.  This matches the
 * Lua v3 behavior where _dirtyMeta() clears path/dir caches but
 * inode cache entries are evicted individually on write.
 * ================================================================ */

static void invalidate_meta_(axfs_volume_t *v) {
    HashMap_AxfsPathKey_uint16_t_clear(&v->path_cache);
}

/* ================================================================
 * INTERNAL SECTOR I/O (partition-relative)
 * ================================================================ */

static int vol_rsec(axfs_volume_t *v, uint32_t rel, void *buf) {
    return v->io->read(v->io->ctx, v->part_offset + rel, buf);
}

static int vol_wsec(axfs_volume_t *v, uint32_t rel, const void *buf) {
    int rc = v->io->write(v->io->ctx, v->part_offset + rel, buf);
    if (rc == 0) v->dirty = 1;
    return rc;
}

static int vol_rblk(axfs_volume_t *v, uint16_t b, void *buf) {
    return vol_rsec(v, v->sb.data_start + b, buf);
}

static int vol_wblk(axfs_volume_t *v, uint16_t b, const void *buf) {
    return vol_wsec(v, v->sb.data_start + b, buf);
}

/* ================================================================
 * BITMAP INTERNALS
 * ================================================================ */

static int bmp_get(const uint8_t *bm, uint32_t sz, uint32_t n) {
    uint32_t by = n / 8;
    return (by < sz) ? ((bm[by] >> (n % 8)) & 1) : 0;
}

static void bmp_set(uint8_t *bm, uint32_t n, int val) {
    uint32_t by = n / 8;
    uint8_t  bi = n % 8;
    if (val) bm[by] |=  (1u << bi);
    else     bm[by] &= ~(1u << bi);
}

static int bmp_find_free(const uint8_t *bm, uint32_t sz, uint32_t max) {
    for (uint32_t i = 0; i < max; i++)
        if (!bmp_get(bm, sz, i)) return (int)i;
    return -1;
}

static void flush_bitmaps(axfs_volume_t *v) {
    uint8_t *s = (uint8_t *)calloc(1, v->sb.sector_size);
    if (!s) return;

    uint32_t c = v->ibmp_size < v->sb.sector_size
               ? v->ibmp_size : v->sb.sector_size;
    memcpy(s, v->ibmp, c);
    vol_wsec(v, AXFS_IBMP_SECTOR, s);

    for (int i = 0; i < v->sb.bbmp_sectors; i++) {
        uint32_t off = i * v->sb.sector_size;
        uint32_t len = v->sb.sector_size;
        memset(s, 0, len);
        if (off < v->bbmp_size) {
            uint32_t ch = (v->bbmp_size - off < len)
                        ? (v->bbmp_size - off) : len;
            memcpy(s, v->bbmp + off, ch);
        }
        vol_wsec(v, v->sb.bbmp_start + i, s);
    }
    free(s);
}

/* ================================================================
 * SUPERBLOCK
 * ================================================================ */

int axfs_parse_super(const uint8_t *r, axfs_super_t *s) {
    if (memcmp(r, AXFS_MAGIC, 4) != 0 || r[4] != AXFS_VERSION)
        return -1;
    s->sector_size   = axfs_be16(r + 5);
    s->total_sectors = axfs_be32(r + 7);
    s->max_inodes    = axfs_be16(r + 11);
    s->max_blocks    = axfs_be16(r + 13);
    s->free_inodes   = axfs_be16(r + 15);
    s->free_blocks   = axfs_be16(r + 17);
    s->data_start    = axfs_be16(r + 19);
    s->itable_start  = axfs_be16(r + 21);
    s->bbmp_start    = axfs_be16(r + 23);
    s->bbmp_sectors  = r[25];
    memcpy(s->label, r + 26, 16);
    s->label[16] = '\0';
    s->ctime      = axfs_be32(r + 42);
    s->mtime      = axfs_be32(r + 46);
    s->generation = axfs_be32(r + 50);
    s->flags      = axfs_be16(r + 54);
    return 0;
}

static void write_super(axfs_volume_t *v) {
    uint8_t b[512];
    memset(b, 0, sizeof(b));
    memcpy(b, AXFS_MAGIC, 4);
    b[4] = AXFS_VERSION;
    axfs_put16(b + 5,  v->sb.sector_size);
    axfs_put32(b + 7,  v->sb.total_sectors);
    axfs_put16(b + 11, v->sb.max_inodes);
    axfs_put16(b + 13, v->sb.max_blocks);
    axfs_put16(b + 15, v->sb.free_inodes);
    axfs_put16(b + 17, v->sb.free_blocks);
    axfs_put16(b + 19, v->sb.data_start);
    axfs_put16(b + 21, v->sb.itable_start);
    axfs_put16(b + 23, v->sb.bbmp_start);
    b[25] = v->sb.bbmp_sectors;
    memcpy(b + 26, v->sb.label, 16);
    axfs_put32(b + 42, v->sb.ctime);
    axfs_put32(b + 46, v->sb.mtime);
    axfs_put32(b + 50, v->sb.generation);
    axfs_put16(b + 54, v->sb.flags);
    vol_wsec(v, 0, b);
    vol_wsec(v, 1, b);
}

/* ================================================================
 * LIFECYCLE
 * ================================================================ */

axfs_volume_t *axfs_mount(axfs_io_t *io, uint32_t part_off) {
    axfs_volume_t *v = (axfs_volume_t *)calloc(1, sizeof(*v));
    if (!v) return NULL;

    v->io = io;
    v->part_offset = part_off;

    /* Read superblock (try primary, then mirror) */
    uint8_t *sec = (uint8_t *)calloc(1, io->sector_size);
    if (!sec) { free(v); return NULL; }

    if (io->read(io->ctx, part_off, sec) != 0 ||
        axfs_parse_super(sec, &v->sb) != 0) {
        /* Try mirror at sector 1 */
        if (io->read(io->ctx, part_off + 1, sec) != 0 ||
            axfs_parse_super(sec, &v->sb) != 0) {
            free(sec); free(v);
            return NULL;
        }
    }
    free(sec);

    uint16_t ss = v->sb.sector_size;
    v->ips = ss / AXFS_INODE_SIZE;
    v->dpb = ss / AXFS_DIRENT_SIZE;
    v->ppb = ss / 4;

    /* Load bitmaps */
    v->ibmp_size = ss;
    v->ibmp = (uint8_t *)calloc(1, ss);
    vol_rsec(v, AXFS_IBMP_SECTOR, v->ibmp);

    v->bbmp_size = v->sb.bbmp_sectors * ss;
    v->bbmp = (uint8_t *)calloc(1, v->bbmp_size);
    for (int i = 0; i < v->sb.bbmp_sectors; i++)
        vol_rsec(v, v->sb.bbmp_start + i, v->bbmp + i * ss);

    /* Initialize caches */
    v->inode_cache = LRU_uint16_t_axfs_inode_t_new(AXFS_INODE_CACHE_SIZE);
    v->path_cache  = HashMap_AxfsPathKey_uint16_t_new();
    v->path_cache_hits   = 0;
    v->path_cache_misses = 0;

    return v;
}

void axfs_flush(axfs_volume_t *v) {
    if (!v || !v->dirty) return;
    flush_bitmaps(v);
    write_super(v);
    v->dirty = 0;
}

void axfs_unmount(axfs_volume_t *v) {
    if (!v) return;
    axfs_flush(v);

    /* Free caches */
    LRU_uint16_t_axfs_inode_t_free(&v->inode_cache);
    HashMap_AxfsPathKey_uint16_t_free(&v->path_cache);

    free(v->ibmp);
    free(v->bbmp);
    free(v);
}

const axfs_super_t *axfs_get_super(const axfs_volume_t *v) {
    return &v->sb;
}

/* ================================================================
 * CACHE MANAGEMENT
 * ================================================================ */

axfs_cache_stats_t axfs_cache_stats(const axfs_volume_t *v) {
    axfs_cache_stats_t s;
    memset(&s, 0, sizeof s);
    if (!v) return s;

    s.inode_hits     = v->inode_cache.hits;
    s.inode_misses   = v->inode_cache.misses;
    s.inode_entries  = LRU_uint16_t_axfs_inode_t_len(&v->inode_cache);
    s.inode_capacity = v->inode_cache.cap;

    s.path_hits    = v->path_cache_hits;
    s.path_misses  = v->path_cache_misses;
    s.path_entries = HashMap_AxfsPathKey_uint16_t_len(&v->path_cache);

    return s;
}

void axfs_invalidate_caches(axfs_volume_t *v) {
    if (!v) return;
    LRU_uint16_t_axfs_inode_t_clear(&v->inode_cache);
    HashMap_AxfsPathKey_uint16_t_clear(&v->path_cache);
}

/* ================================================================
 * BITMAP / ALLOCATION
 * ================================================================ */

int axfs_alloc_inode(axfs_volume_t *v) {
    int n = bmp_find_free(v->ibmp, v->ibmp_size, v->sb.max_inodes);
    if (n < 0) return -ENOSPC;
    bmp_set(v->ibmp, n, 1);
    v->sb.free_inodes--;
    v->dirty = 1;
    return n;
}

void axfs_free_inode(axfs_volume_t *v, uint16_t n) {
    bmp_set(v->ibmp, n, 0);
    v->sb.free_inodes++;
    v->dirty = 1;
}

int axfs_alloc_block(axfs_volume_t *v) {
    int n = bmp_find_free(v->bbmp, v->bbmp_size, v->sb.max_blocks);
    if (n < 0) return -ENOSPC;
    bmp_set(v->bbmp, n, 1);
    v->sb.free_blocks--;
    v->dirty = 1;
    return n;
}

void axfs_free_block(axfs_volume_t *v, uint16_t n) {
    bmp_set(v->bbmp, n, 0);
    v->sb.free_blocks++;
    v->dirty = 1;
}

/* ================================================================
 * INODE I/O — with LRU cache
 *
 * axfs_read_inode: Check the LRU cache first.  On hit, copy the
 *   cached inode to *out and return immediately (O(1), no disk I/O).
 *   On miss, read from disk, parse, store in cache, then return.
 *
 * axfs_write_inode: Invalidate (delete) the cache entry for this
 *   inode number BEFORE writing to disk.  This ensures that the
 *   next read will fetch the fresh data from disk, avoiding stale
 *   cache entries.
 * ================================================================ */

int axfs_read_inode(axfs_volume_t *v, uint16_t ino, axfs_inode_t *out) {
    /* ---- LRU cache lookup ---- */
    axfs_inode_t *cached = LRU_uint16_t_axfs_inode_t_get(
        &v->inode_cache, ino);
    if (cached) {
        *out = *cached;
        return 0;
    }

    /* ---- Cache miss: read from disk ---- */
    uint16_t si = ino / v->ips;
    uint16_t so = (ino % v->ips) * AXFS_INODE_SIZE;

    uint8_t *buf = (uint8_t *)calloc(1, v->sb.sector_size);
    if (!buf) return -ENOMEM;

    int rc = vol_rsec(v, v->sb.itable_start + si, buf);
    if (rc) { free(buf); return rc; }

    const uint8_t *p = buf + so;
    out->itype     = axfs_be16(p);
    out->mode      = axfs_be16(p + 2);
    out->uid       = axfs_be16(p + 4);
    out->gid       = axfs_be16(p + 6);
    out->size      = axfs_be32(p + 8);
    out->ctime     = axfs_be32(p + 12);
    out->mtime     = axfs_be32(p + 16);
    out->links     = axfs_be16(p + 20);
    out->flags     = p[22];
    out->n_extents = p[23];
    out->indirect  = axfs_be16(p + 76);

    if (out->flags & AXFS_FLAG_INLINE) {
        uint32_t c = out->size < AXFS_MAX_INLINE ? out->size : AXFS_MAX_INLINE;
        memcpy(out->inline_data, p + 24, c);
        memset(out->extents, 0, sizeof(out->extents));
    } else {
        memset(out->inline_data, 0, sizeof(out->inline_data));
        int ne = out->n_extents < AXFS_MAX_INODE_EXT
               ? out->n_extents : AXFS_MAX_INODE_EXT;
        for (int i = 0; i < AXFS_MAX_INODE_EXT; i++) {
            if (i < ne) {
                out->extents[i].start = axfs_be16(p + 24 + i * 4);
                out->extents[i].count = axfs_be16(p + 24 + i * 4 + 2);
            } else {
                out->extents[i].start = 0;
                out->extents[i].count = 0;
            }
        }
    }

    free(buf);

    /* ---- Populate LRU cache ---- */
    LRU_uint16_t_axfs_inode_t_put(&v->inode_cache, ino, *out);

    return 0;
}

int axfs_write_inode(axfs_volume_t *v, uint16_t ino, const axfs_inode_t *in) {
    /* ---- Invalidate LRU cache entry for this inode ---- */
    LRU_uint16_t_axfs_inode_t_del(&v->inode_cache, ino);

    uint16_t si = ino / v->ips;
    uint16_t so = (ino % v->ips) * AXFS_INODE_SIZE;

    uint8_t *buf = (uint8_t *)calloc(1, v->sb.sector_size);
    if (!buf) return -ENOMEM;
    vol_rsec(v, v->sb.itable_start + si, buf);

    uint8_t *p = buf + so;
    memset(p, 0, AXFS_INODE_SIZE);
    axfs_put16(p,      in->itype);
    axfs_put16(p + 2,  in->mode);
    axfs_put16(p + 4,  in->uid);
    axfs_put16(p + 6,  in->gid);
    axfs_put32(p + 8,  in->size);
    axfs_put32(p + 12, in->ctime);
    axfs_put32(p + 16, in->mtime);
    axfs_put16(p + 20, in->links);
    p[22] = in->flags;
    p[23] = in->n_extents;

    if (in->flags & AXFS_FLAG_INLINE) {
        uint32_t c = in->size < AXFS_MAX_INLINE ? in->size : AXFS_MAX_INLINE;
        memcpy(p + 24, in->inline_data, c);
    } else {
        int ne = in->n_extents < AXFS_MAX_INODE_EXT
               ? in->n_extents : AXFS_MAX_INODE_EXT;
        for (int i = 0; i < ne; i++) {
            axfs_put16(p + 24 + i * 4,     in->extents[i].start);
            axfs_put16(p + 24 + i * 4 + 2, in->extents[i].count);
        }
    }
    axfs_put16(p + 76, in->indirect);

    int rc = vol_wsec(v, v->sb.itable_start + si, buf);
    free(buf);
    return rc;
}

/* ================================================================
 * EXTENT HELPERS — Vec-based block enumeration
 * ================================================================ */

Vec_uint16_t axfs_get_blocks(axfs_volume_t *v, const axfs_inode_t *in) {
    Vec_uint16_t bl = Vec_uint16_t_new();
    if (in->flags & AXFS_FLAG_INLINE) return bl;

    int ne = in->n_extents < AXFS_MAX_INODE_EXT
           ? in->n_extents : AXFS_MAX_INODE_EXT;

    for (int i = 0; i < ne; i++) {
        if (!in->extents[i].count && !in->extents[i].start) continue;
        for (int j = 0; j < in->extents[i].count; j++)
            Vec_uint16_t_push(&bl, in->extents[i].start + j);
    }

    if (in->n_extents > AXFS_MAX_INODE_EXT && in->indirect > 0) {
        uint8_t *ib = (uint8_t *)calloc(1, v->sb.sector_size);
        if (ib && vol_rblk(v, in->indirect, ib) == 0) {
            for (int i = 0; i < (int)v->ppb; i++) {
                uint16_t s = axfs_be16(ib + i * 4);
                uint16_t c = axfs_be16(ib + i * 4 + 2);
                for (int j = 0; j < c; j++)
                    Vec_uint16_t_push(&bl, s + j);
            }
        }
        free(ib);
    }

    return bl;
}

void axfs_free_blocks(axfs_volume_t *v, const axfs_inode_t *in) {
    if (in->flags & AXFS_FLAG_INLINE) return;
    Vec_uint16_t bl = axfs_get_blocks(v, in);
    for (size_t i = 0; i < bl.len; i++)
        axfs_free_block(v, bl.data[i]);
    Vec_uint16_t_free(&bl);
    if (in->indirect > 0)
        axfs_free_block(v, in->indirect);
}

/* ================================================================
 * DIRECTORY OPERATIONS — Vec-based results, with cache invalidation
 * ================================================================ */

int axfs_dir_lookup(axfs_volume_t *v, uint16_t dir_ino,
                    const char *name, uint16_t *out_ino) {
    axfs_inode_t dir;
    int rc = axfs_read_inode(v, dir_ino, &dir);
    if (rc) return rc;
    if (dir.itype != AXFS_TYPE_DIR) return -ENOTDIR;

    Vec_uint16_t bl = axfs_get_blocks(v, &dir);
    uint8_t *buf = (uint8_t *)calloc(1, v->sb.sector_size);
    int found = 0;

    for (size_t b = 0; b < bl.len && !found; b++) {
        if (vol_rblk(v, bl.data[b], buf) != 0) continue;
        for (int i = 0; i < (int)v->dpb; i++) {
            const uint8_t *p = buf + i * AXFS_DIRENT_SIZE;
            uint16_t ino = axfs_be16(p);
            if (!ino) continue;
            uint8_t nl = p[3];
            if (nl > AXFS_NAME_MAX) nl = AXFS_NAME_MAX;
            if (nl == strlen(name) && memcmp(p + 4, name, nl) == 0) {
                *out_ino = ino;
                found = 1;
                break;
            }
        }
    }

    free(buf);
    Vec_uint16_t_free(&bl);
    return found ? 0 : -ENOENT;
}

Vec_axfs_dirent_t axfs_dir_list(axfs_volume_t *v, uint16_t dir_ino) {
    Vec_axfs_dirent_t result = Vec_axfs_dirent_t_new();

    axfs_inode_t dir;
    if (axfs_read_inode(v, dir_ino, &dir) != 0) return result;
    if (dir.itype != AXFS_TYPE_DIR) return result;

    Vec_uint16_t bl = axfs_get_blocks(v, &dir);
    uint8_t *buf = (uint8_t *)calloc(1, v->sb.sector_size);

    for (size_t b = 0; b < bl.len; b++) {
        if (vol_rblk(v, bl.data[b], buf) != 0) continue;
        for (int i = 0; i < (int)v->dpb; i++) {
            const uint8_t *p = buf + i * AXFS_DIRENT_SIZE;
            axfs_dirent_t de;
            de.inode    = axfs_be16(p);
            de.itype    = p[2];
            de.name_len = p[3];
            if (!de.inode) continue;
            if (de.name_len > AXFS_NAME_MAX) de.name_len = AXFS_NAME_MAX;
            memcpy(de.name, p + 4, de.name_len);
            de.name[de.name_len] = '\0';
            Vec_axfs_dirent_t_push(&result, de);
        }
    }

    free(buf);
    Vec_uint16_t_free(&bl);
    return result;
}

int axfs_dir_add(axfs_volume_t *v, uint16_t dir_ino,
                 uint16_t child_ino, uint8_t child_type,
                 const char *name) {
    axfs_inode_t dir;
    int rc = axfs_read_inode(v, dir_ino, &dir);
    if (rc) return rc;

    Vec_uint16_t bl = axfs_get_blocks(v, &dir);
    uint8_t *buf = (uint8_t *)calloc(1, v->sb.sector_size);
    if (!buf) { Vec_uint16_t_free(&bl); return -ENOMEM; }

    size_t nl = strlen(name);
    if (nl > AXFS_NAME_MAX) nl = AXFS_NAME_MAX;

    for (size_t b = 0; b < bl.len; b++) {
        if (vol_rblk(v, bl.data[b], buf) != 0) continue;
        for (int i = 0; i < (int)v->dpb; i++) {
            uint8_t *p = buf + i * AXFS_DIRENT_SIZE;
            if (axfs_be16(p) == 0) {
                axfs_put16(p, child_ino);
                p[2] = child_type;
                p[3] = (uint8_t)nl;
                memset(p + 4, 0, 28);
                memcpy(p + 4, name, nl);
                vol_wblk(v, bl.data[b], buf);
                dir.mtime = (uint32_t)time(NULL);
                dir.size += AXFS_DIRENT_SIZE;
                axfs_write_inode(v, dir_ino, &dir);
                /* Invalidate path cache — directory structure changed */
                invalidate_meta_(v);
                free(buf);
                Vec_uint16_t_free(&bl);
                return 0;
            }
        }
    }

    free(buf);
    Vec_uint16_t_free(&bl);
    return -ENOSPC;
}

int axfs_dir_remove(axfs_volume_t *v, uint16_t dir_ino, const char *name) {
    axfs_inode_t dir;
    int rc = axfs_read_inode(v, dir_ino, &dir);
    if (rc) return rc;

    Vec_uint16_t bl = axfs_get_blocks(v, &dir);
    uint8_t *buf = (uint8_t *)calloc(1, v->sb.sector_size);
    if (!buf) { Vec_uint16_t_free(&bl); return -ENOMEM; }

    for (size_t b = 0; b < bl.len; b++) {
        if (vol_rblk(v, bl.data[b], buf) != 0) continue;
        for (int i = 0; i < (int)v->dpb; i++) {
            uint8_t *p = buf + i * AXFS_DIRENT_SIZE;
            if (!axfs_be16(p)) continue;
            uint8_t nl = p[3];
            if (nl > AXFS_NAME_MAX) nl = AXFS_NAME_MAX;
            if (nl == strlen(name) && memcmp(p + 4, name, nl) == 0) {
                memset(p, 0, AXFS_DIRENT_SIZE);
                vol_wblk(v, bl.data[b], buf);
                dir.mtime = (uint32_t)time(NULL);
                axfs_write_inode(v, dir_ino, &dir);
                /* Invalidate path cache — directory structure changed */
                invalidate_meta_(v);
                free(buf);
                Vec_uint16_t_free(&bl);
                return 0;
            }
        }
    }

    free(buf);
    Vec_uint16_t_free(&bl);
    return -ENOENT;
}

/* ================================================================
 * PATH RESOLUTION — with HashMap cache
 *
 * On cache hit: O(1) lookup + return.
 * On cache miss: walk the directory tree (as before), then store
 * the result in the cache for future lookups.
 *
 * Paths longer than AXFS_PATH_KEY_MAX are resolved normally but
 * not cached (the AxfsPathKey struct can't hold them).
 * ================================================================ */

int axfs_resolve(axfs_volume_t *v, const char *path, uint16_t *out) {
    if (!path || !path[0] || (path[0] == '/' && !path[1])) {
        *out = AXFS_ROOT_INODE;
        return 0;
    }

    /* ---- Path cache lookup ---- */
    size_t path_len = strlen(path);
    int cacheable = (path_len > 0 && path_len <= AXFS_PATH_KEY_MAX);
    AxfsPathKey pk;

    if (cacheable) {
        pk = AxfsPathKey_from(path);
        uint16_t *cached = HashMap_AxfsPathKey_uint16_t_get(
            &v->path_cache, pk);
        if (cached) {
            v->path_cache_hits++;
            *out = *cached;
            return 0;
        }
        v->path_cache_misses++;
    }

    /* ---- Cache miss: walk the path ---- */
    const char *walk = path;
    if (walk[0] == '/') walk++;

    uint16_t cur = AXFS_ROOT_INODE;
    char seg[28];

    while (*walk) {
        const char *sl = strchr(walk, '/');
        size_t len = sl ? (size_t)(sl - walk) : strlen(walk);
        if (!len) { walk++; continue; }
        if (len > AXFS_NAME_MAX) return -ENAMETOOLONG;

        memcpy(seg, walk, len);
        seg[len] = '\0';
        walk += len;
        if (*walk == '/') walk++;

        if (!strcmp(seg, ".")) continue;
        if (!strcmp(seg, "..")) {
            uint16_t p;
            if (axfs_dir_lookup(v, cur, "..", &p) == 0) cur = p;
            continue;
        }

        int rc = axfs_dir_lookup(v, cur, seg, &cur);
        if (rc) return rc;
    }

    *out = cur;

    /* ---- Cache result ---- */
    if (cacheable) {
        HashMap_AxfsPathKey_uint16_t_put(&v->path_cache, pk, cur);
    }

    return 0;
}

int axfs_resolve_parent(axfs_volume_t *v, const char *path,
                        uint16_t *par, const char **base) {
    const char *ls = strrchr(path, '/');
    if (!ls) { *par = AXFS_ROOT_INODE; *base = path; return 0; }
    *base = ls + 1;
    if (ls == path) { *par = AXFS_ROOT_INODE; return 0; }

    char pp[AXFS_MAX_PATH];
    size_t pl = ls - path;
    if (pl >= AXFS_MAX_PATH) return -ENAMETOOLONG;
    memcpy(pp, path, pl);
    pp[pl] = '\0';
    return axfs_resolve(v, pp, par);
}

/* ================================================================
 * FILE DATA I/O
 * ================================================================ */

int axfs_read_data(axfs_volume_t *v, const axfs_inode_t *in,
                   void *out, size_t sz, uint64_t off) {
    if (off >= in->size) return 0;
    if (off + sz > in->size) sz = in->size - (size_t)off;
    if (!sz) return 0;

    if (in->flags & AXFS_FLAG_INLINE) {
        if (off >= AXFS_MAX_INLINE) return 0;
        size_t av = AXFS_MAX_INLINE - (size_t)off;
        if (sz > av) sz = av;
        memcpy(out, in->inline_data + off, sz);
        return (int)sz;
    }

    Vec_uint16_t bl = axfs_get_blocks(v, in);
    uint16_t ss = v->sb.sector_size;
    uint8_t *buf = (uint8_t *)calloc(1, ss);
    if (!buf) { Vec_uint16_t_free(&bl); return -ENOMEM; }

    size_t tot = 0;
    uint32_t bi = (uint32_t)(off / ss);
    uint32_t bo = (uint32_t)(off % ss);

    while (tot < sz && bi < bl.len) {
        if (vol_rblk(v, bl.data[bi], buf) != 0) break;
        size_t ch = ss - bo;
        if (ch > sz - tot) ch = sz - tot;
        memcpy((char *)out + tot, buf + bo, ch);
        tot += ch;
        bo = 0;
        bi++;
    }

    free(buf);
    Vec_uint16_t_free(&bl);
    return (int)tot;
}

int axfs_write_data(axfs_volume_t *v, uint16_t ino,
                    const void *data, uint32_t sz) {
    axfs_inode_t in;
    int rc = axfs_read_inode(v, ino, &in);
    if (rc) return rc;

    axfs_free_blocks(v, &in);
    in.size  = sz;
    in.mtime = (uint32_t)time(NULL);

    if (sz <= AXFS_MAX_INLINE) {
        in.flags     = AXFS_FLAG_INLINE;
        in.n_extents = 0;
        in.indirect  = 0;
        memset(in.inline_data, 0, AXFS_MAX_INLINE);
        if (sz) memcpy(in.inline_data, data, sz);
        memset(in.extents, 0, sizeof(in.extents));
    } else {
        in.flags = 0;
        uint16_t ss = v->sb.sector_size;
        uint16_t need = (sz + ss - 1) / ss;

        /* Allocate blocks using Vec — no fixed limit */
        Vec_uint16_t alloc = Vec_uint16_t_new();
        for (int i = 0; i < need; i++) {
            int b = axfs_alloc_block(v);
            if (b < 0) {
                /* Rollback */
                for (size_t j = 0; j < alloc.len; j++)
                    axfs_free_block(v, alloc.data[j]);
                Vec_uint16_t_free(&alloc);
                return -ENOSPC;
            }
            Vec_uint16_t_push(&alloc, (uint16_t)b);
        }

        /* Write data to allocated blocks */
        {
            uint8_t *zb = (uint8_t *)calloc(1, ss);
            for (size_t i = 0; i < alloc.len; i++) {
                memset(zb, 0, ss);
                uint32_t o = (uint32_t)i * ss;
                uint32_t c = (sz - o < ss) ? (sz - o) : ss;
                memcpy(zb, (const uint8_t *)data + o, c);
                vol_wblk(v, alloc.data[i], zb);
            }
            free(zb);
        }

        /* Build extent list (coalesce consecutive blocks) */
        int ne = 0;
        memset(in.extents, 0, sizeof(in.extents));
        in.indirect = 0;

        uint16_t run_start = alloc.data[0];
        uint16_t run_count = 1;

        for (size_t i = 1; i < alloc.len; i++) {
            if (alloc.data[i] == run_start + run_count) {
                run_count++;
            } else {
                if (ne < AXFS_MAX_INODE_EXT) {
                    in.extents[ne].start = run_start;
                    in.extents[ne].count = run_count;
                    ne++;
                }
                run_start = alloc.data[i];
                run_count = 1;
            }
        }
        if (ne < AXFS_MAX_INODE_EXT) {
            in.extents[ne].start = run_start;
            in.extents[ne].count = run_count;
            ne++;
        }
        in.n_extents = (uint8_t)ne;
        Vec_uint16_t_free(&alloc);
    }

    axfs_write_inode(v, ino, &in);
    v->dirty = 1;
    return 0;
}

/* ================================================================
 * HIGH-LEVEL OPERATIONS
 * ================================================================ */

int axfs_stat(axfs_volume_t *v, const char *path, axfs_inode_t *out) {
    uint16_t ino;
    CT_TRY_INT(axfs_resolve(v, path, &ino));
    return axfs_read_inode(v, ino, out);
}

int axfs_create(axfs_volume_t *v, const char *path) {
    uint16_t par;
    const char *base;
    CT_TRY_INT(axfs_resolve_parent(v, path, &par, &base));
    if (strlen(base) > AXFS_NAME_MAX) return -ENAMETOOLONG;

    int ni = axfs_alloc_inode(v);
    if (ni < 0) return -ENOSPC;

    axfs_inode_t in;
    memset(&in, 0, sizeof(in));
    in.itype = AXFS_TYPE_FILE;
    in.mode  = 0x1B6;
    in.links = 1;
    in.ctime = in.mtime = (uint32_t)time(NULL);
    in.flags = AXFS_FLAG_INLINE;
    axfs_write_inode(v, (uint16_t)ni, &in);

    int rc = axfs_dir_add(v, par, (uint16_t)ni, AXFS_TYPE_FILE, base);
    if (rc) { axfs_free_inode(v, (uint16_t)ni); return rc; }
    return 0;
}

int axfs_unlink(axfs_volume_t *v, const char *path) {
    uint16_t par;
    const char *base;
    CT_TRY_INT(axfs_resolve_parent(v, path, &par, &base));

    uint16_t ino;
    CT_TRY_INT(axfs_dir_lookup(v, par, base, &ino));

    axfs_inode_t in;
    axfs_read_inode(v, ino, &in);
    if (in.itype == AXFS_TYPE_DIR) return -EISDIR;

    axfs_free_blocks(v, &in);
    in.itype = AXFS_TYPE_FREE;
    axfs_write_inode(v, ino, &in);
    axfs_free_inode(v, ino);
    axfs_dir_remove(v, par, base);
    return 0;
}

int axfs_mkdir(axfs_volume_t *v, const char *path) {
    uint16_t par;
    const char *base;
    CT_TRY_INT(axfs_resolve_parent(v, path, &par, &base));

    int ni = axfs_alloc_inode(v);
    if (ni < 0) return -ENOSPC;

    int nb = axfs_alloc_block(v);
    if (nb < 0) { axfs_free_inode(v, (uint16_t)ni); return -ENOSPC; }

    uint8_t *db = (uint8_t *)calloc(1, v->sb.sector_size);
    axfs_put16(db, (uint16_t)ni);
    db[2] = AXFS_TYPE_DIR; db[3] = 1; db[4] = '.';
    axfs_put16(db + 32, par);
    db[34] = AXFS_TYPE_DIR; db[35] = 2; db[36] = '.'; db[37] = '.';
    vol_wblk(v, (uint16_t)nb, db);
    free(db);

    axfs_inode_t in;
    memset(&in, 0, sizeof(in));
    in.itype = AXFS_TYPE_DIR;
    in.mode  = 0x1FF;
    in.size  = 2 * AXFS_DIRENT_SIZE;
    in.ctime = in.mtime = (uint32_t)time(NULL);
    in.links = 2;
    in.n_extents = 1;
    in.extents[0].start = (uint16_t)nb;
    in.extents[0].count = 1;
    axfs_write_inode(v, (uint16_t)ni, &in);

    axfs_dir_add(v, par, (uint16_t)ni, AXFS_TYPE_DIR, base);
    return 0;
}

int axfs_rmdir(axfs_volume_t *v, const char *path) {
    uint16_t par;
    const char *base;
    CT_TRY_INT(axfs_resolve_parent(v, path, &par, &base));

    uint16_t ino;
    CT_TRY_INT(axfs_dir_lookup(v, par, base, &ino));

    axfs_inode_t in;
    axfs_read_inode(v, ino, &in);
    if (in.itype != AXFS_TYPE_DIR) return -ENOTDIR;

    axfs_free_blocks(v, &in);
    in.itype = AXFS_TYPE_FREE;
    axfs_write_inode(v, ino, &in);
    axfs_free_inode(v, ino);
    axfs_dir_remove(v, par, base);
    return 0;
}

int axfs_rename(axfs_volume_t *v, const char *from, const char *to) {
    uint16_t sp, dp;
    const char *sn, *dn;
    CT_TRY_INT(axfs_resolve_parent(v, from, &sp, &sn));
    CT_TRY_INT(axfs_resolve_parent(v, to, &dp, &dn));

    uint16_t ino;
    CT_TRY_INT(axfs_dir_lookup(v, sp, sn, &ino));

    axfs_inode_t in;
    axfs_read_inode(v, ino, &in);

    /* Remove destination if exists */
    uint16_t di;
    if (axfs_dir_lookup(v, dp, dn, &di) == 0) {
        axfs_inode_t din;
        axfs_read_inode(v, di, &din);
        axfs_free_blocks(v, &din);
        din.itype = AXFS_TYPE_FREE;
        axfs_write_inode(v, di, &din);
        axfs_free_inode(v, di);
        axfs_dir_remove(v, dp, dn);
    }

    axfs_dir_remove(v, sp, sn);
    axfs_dir_add(v, dp, ino, (uint8_t)in.itype, dn);
    return 0;
}

int axfs_truncate(axfs_volume_t *v, const char *path, uint32_t new_size) {
    uint16_t ino;
    CT_TRY_INT(axfs_resolve(v, path, &ino));

    axfs_inode_t in;
    CT_TRY_INT(axfs_read_inode(v, ino, &in));
    if (new_size == in.size) return 0;

    char *tmp = (char *)calloc(1, new_size > 0 ? new_size : 1);
    if (!tmp) return -ENOMEM;

    if (in.size > 0 && new_size > 0) {
        uint32_t c = in.size < new_size ? in.size : new_size;
        axfs_read_data(v, &in, tmp, c, 0);
    }

    int rc = axfs_write_data(v, ino, tmp, new_size);
    free(tmp);
    return rc;
}

/* ================================================================
 * RDB PARTITION SCANNER
 * ================================================================ */

int axfs_scan_partitions(const void *disk, size_t disk_size,
                         uint16_t ss,
                         axfs_partition_info_t *out, int max_parts) {
    const uint8_t *d = (const uint8_t *)disk;
    int count = 0;

    /* Amiga RDB at sector 0? */
    if (disk_size >= 4 && memcmp(d, "RDSK", 4) == 0) {
        int32_t ns = (int32_t)axfs_be32(d + 24);
        for (int safety = 0; safety < 16 && ns >= 0; safety++) {
            uint64_t po = (uint64_t)(uint32_t)ns * ss;
            if (po + ss > disk_size) break;
            const uint8_t *q = d + po;
            if (memcmp(q, "PART", 4) != 0) break;

            if (axfs_be32(q + 64) == 0x41584632 && count < max_parts) {
                uint32_t start = axfs_be32(q + 56);
                uint32_t size  = axfs_be32(q + 60);
                out[count].byte_offset   = (uint64_t)start * ss;
                out[count].size_sectors  = size;

                /* Extract label from superblock */
                uint64_t sb_off = out[count].byte_offset;
                if (sb_off + ss <= disk_size && memcmp(d + sb_off, "AXF2", 4) == 0) {
                    memcpy(out[count].label, d + sb_off + 26, 16);
                    out[count].label[16] = '\0';
                } else {
                    snprintf(out[count].label, 32, "AXFS_%d", count);
                }
                count++;
            }
            ns = (int32_t)axfs_be32(q + 16);
        }
        return count;
    }

    /* Bare AXFS at offset 0? */
    if (disk_size >= 4 && memcmp(d, "AXF2", 4) == 0) {
        out[0].byte_offset  = 0;
        out[0].size_sectors = 0;
        memcpy(out[0].label, d + 26, 16);
        out[0].label[16] = '\0';
        return 1;
    }

    /* Mirror at sector 1? */
    if (disk_size >= (size_t)ss + 4 && memcmp(d + ss, "AXF2", 4) == 0) {
        out[0].byte_offset  = 0;
        out[0].size_sectors = 0;
        memcpy(out[0].label, d + ss + 26, 16);
        out[0].label[16] = '\0';
        return 1;
    }

    return 0;
}