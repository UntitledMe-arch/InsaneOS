#include "kernel.h"
#include "cfs.h"
#include "block.h"

/*
 * CFS: superblock + fixed entry table + raw file data.
 *
 * The boot initrd is mounted at /ram and uses an in-memory RAM overlay for
 * writes.  CFS filesystems on block devices can additionally be mounted at
 * directories below /ram; their files are read from and persisted directly
 * to the block device.
 */

typedef struct cfs_node {
    char name[CFS_MAX_NAME];
    uint8_t type;
    uint16_t perms;
    uint32_t owner;
    uint32_t size;
    const uint8_t *data; /* for base image */
    uint8_t *overlay_data; /* for ram overlay */
    size_t overlay_cap;
    int overlay;
    int used;
    int mount_idx;   /* 0 = root RAM mount, 1.. = block-device mount */
    int disk_entry;  /* on-disk entry table index, -1 if none */
    uint32_t disk_offset; /* byte offset of file data on disk */
} cfs_node_t;

#define CFS_MAX_MOUNTS 8
#define CFS_MAX_NODES  2048
#define CFS_SECTOR_BUF_MAX 4096

typedef struct {
    int used;
    int is_disk;
    char mountpoint[CFS_MAX_NAME];
    char devname[32];
    int blk_idx;
    uint32_t sector_size;
    uint64_t device_bytes;
    uint32_t capacity;
    cfs_super_t sb;
} cfs_mount_t;

static cfs_node_t nodes[CFS_MAX_NODES];
static int node_count = 0;
static char mountpoint[32] = "/ram";
static const uint8_t *g_image = NULL;
static size_t g_image_size = 0;

static cfs_mount_t mounts[CFS_MAX_MOUNTS];
static uint8_t g_sector_buf[CFS_SECTOR_BUF_MAX] __attribute__((aligned(512)));
static uint8_t g_verify_chunk[512];
static cfs_disk_entry_t g_mount_tbl[CFS_MAX_FILES];
/* Cached on-disk entry table for each active disk mount. Kept coherent by
 * disk_write_entry() so metadata scans never need per-entry disk reads. */
static cfs_disk_entry_t g_tables[CFS_MAX_MOUNTS][CFS_MAX_FILES];

static uint32_t fnv1a(const uint8_t *data, size_t len) {
    uint32_t h = 2166136261u;
    for (size_t i = 0; i < len; i++) { h ^= data[i]; h *= 16777619u; }
    return h;
}

static int entry_name_ok(const char name[CFS_MAX_NAME]) {
    for (size_t i = 0; i < CFS_MAX_NAME; i++)
        if (name[i] == '\0') return 1;
    return 0;
}

/* Normalize a path into the mounted namespace: resolve the mountpoint
 * prefix, repeated slashes, ".", ".." and trailing slashes. ".." never
 * climbs above the mount root. Returns 0 on success, -1 if the result does
 * not fit in outsz (never silently truncates). */
static int norm_path(const char *in, char *out, size_t outsz) {
    if (!out || outsz == 0) return -1;
    const char *mp = mountpoint;
    size_t mplen = kstrlen(mp);
    if (mplen == 0 || mplen + 1 > outsz) return -1;
    kmemcpy(out, mp, mplen);
    size_t n = mplen;
    out[n] = '\0';

    const char *p = in ? in : "";
    if (*p == '/') {
        while (*p == '/') p++;
        if (mp[0] == '/') {
            const char *mpn = mp + 1;
            size_t ml = kstrlen(mpn);
            if (ml && kstrncmp(p, mpn, ml) == 0 &&
                (p[ml] == '\0' || p[ml] == '/'))
                p += ml;
        }
    }

    while (*p) {
        while (*p == '/') p++;
        if (!*p) break;
        const char *start = p;
        while (*p && *p != '/') p++;
        size_t clen = (size_t)(p - start);
        if (clen == 1 && start[0] == '.') continue;
        if (clen == 2 && start[0] == '.' && start[1] == '.') {
            if (n > mplen) {
                while (n > mplen && out[n - 1] != '/') n--;
                if (n > mplen) n--;
                out[n] = '\0';
            }
            continue;
        }
        if (n + 1 + clen >= outsz) return -1;
        out[n++] = '/';
        kmemcpy(out + n, start, clen);
        n += clen;
        out[n] = '\0';
    }
    return 0;
}

static void trim_nodes(void) {
    while (node_count > 0 && !nodes[node_count - 1].used) node_count--;
}

static cfs_node_t *find_node_norm(const char *np) {
    for (int i = 0; i < node_count; i++) {
        if (nodes[i].used && kstrcmp(nodes[i].name, np) == 0) return &nodes[i];
    }
    return NULL;
}

static cfs_node_t *find_node(const char *path) {
    char np[CFS_MAX_NAME];
    if (norm_path(path, np, sizeof(np)) != 0) return NULL;
    return find_node_norm(np);
}

static int have_free_node_slot(void) {
    for (int i = 0; i < node_count; i++) {
        if (!nodes[i].used) return 1;
    }
    return node_count < CFS_MAX_NODES;
}

/* Allocate a zeroed node slot (reusing holes left by unlink). */
static cfs_node_t *alloc_node(void) {
    int slot = -1;
    for (int i = 0; i < node_count; i++) {
        if (!nodes[i].used) { slot = i; break; }
    }
    if (slot < 0) {
        if (node_count >= CFS_MAX_NODES) return NULL;
        slot = node_count++;
    }
    cfs_node_t *n = &nodes[slot];
    kmemset(n, 0, sizeof(*n));
    return n;
}

static cfs_node_t *add_node_full(const char *np, uint8_t type, uint16_t perms,
                                 uint32_t owner, uint32_t size,
                                 const uint8_t *data, uint8_t *odata,
                                 int overlay, int mount_idx, int disk_entry,
                                 uint32_t disk_offset) {
    cfs_node_t *n = alloc_node();
    if (!n) return NULL;
    kstrncpy(n->name, np, sizeof(n->name));
    n->type = type;
    n->perms = perms;
    n->owner = owner;
    n->size = size;
    n->data = data;
    n->overlay_data = odata;
    n->overlay = overlay;
    n->mount_idx = mount_idx;
    n->disk_entry = disk_entry;
    n->disk_offset = disk_offset;
    n->used = 1;
    return n;
}

static cfs_node_t *add_node(const char *path, uint8_t type, uint16_t perms,
                            uint32_t owner, uint32_t size, const uint8_t *data,
                            uint8_t *odata, int overlay) {
    char np[CFS_MAX_NAME];
    if (norm_path(path, np, sizeof(np)) != 0) return NULL;
    return add_node_full(np, type, perms, owner, size, data, odata, overlay,
                         0, -1, 0);
}

/* ------------------------------------------------------------------ */
/* Block-device byte level helpers                                    */
/* ------------------------------------------------------------------ */

static int disk_io_range_ok(const cfs_mount_t *m, uint64_t off, uint32_t len) {
    if (!m || m->sector_size == 0 ||
        m->sector_size > CFS_SECTOR_BUF_MAX || m->devname[0] == '\0')
        return 0;
    if (off > (uint64_t)m->capacity) return 0;
    if ((uint64_t)len > (uint64_t)m->capacity - off) return 0;
    return 1;
}

static int disk_read_bytes(const cfs_mount_t *m, uint64_t off, void *dst,
                           uint32_t len) {
    if (len == 0) return 0;
    if (!dst) return -1;
    if (!disk_io_range_ok(m, off, len)) return -1;
    uint8_t *out = (uint8_t *)dst;
    uint32_t ss = m->sector_size;
    uint32_t max_secs = CFS_SECTOR_BUF_MAX / ss;
    if (max_secs == 0) return -1;
    if (max_secs > 64) max_secs = 64;
    while (len > 0) {
        uint64_t lba = off / ss;
        uint32_t so = (uint32_t)(off % ss);
        if (so == 0 && len >= ss) {
            uint32_t nsec = len / ss;
            if (nsec > max_secs) nsec = max_secs;
            if (blk_read(m->devname, lba, g_sector_buf,
                         (uint16_t)nsec) != 0)
                return -1;
            uint32_t bytes = nsec * ss;
            kmemcpy(out, g_sector_buf, bytes);
            out += bytes;
            off += bytes;
            len -= bytes;
        } else {
            uint32_t chunk = ss - so;
            if (chunk > len) chunk = len;
            if (blk_read(m->devname, lba, g_sector_buf, 1) != 0) return -1;
            kmemcpy(out, g_sector_buf + so, chunk);
            out += chunk;
            off += chunk;
            len -= chunk;
        }
    }
    return 0;
}

static int disk_write_bytes(const cfs_mount_t *m, uint64_t off,
                            const void *src, uint32_t len) {
    if (len == 0) return 0;
    if (!src) return -1;
    if (!disk_io_range_ok(m, off, len)) return -1;
    const uint8_t *in = (const uint8_t *)src;
    uint32_t ss = m->sector_size;
    uint32_t max_secs = CFS_SECTOR_BUF_MAX / ss;
    if (max_secs == 0) return -1;
    if (max_secs > 64) max_secs = 64;
    while (len > 0) {
        uint64_t lba = off / ss;
        uint32_t so = (uint32_t)(off % ss);
        if (so == 0 && len >= ss) {
            uint32_t nsec = len / ss;
            if (nsec > max_secs) nsec = max_secs;
            uint32_t bytes = nsec * ss;
            kmemcpy(g_sector_buf, in, bytes);
            if (blk_write(m->devname, lba, g_sector_buf,
                          (uint16_t)nsec) != 0)
                return -1;
            in += bytes;
            off += bytes;
            len -= bytes;
        } else {
            uint32_t chunk = ss - so;
            if (chunk > len) chunk = len;
            if (blk_read(m->devname, lba, g_sector_buf, 1) != 0) return -1;
            kmemcpy(g_sector_buf + so, in, chunk);
            if (blk_write(m->devname, lba, g_sector_buf, 1) != 0) return -1;
            in += chunk;
            off += chunk;
            len -= chunk;
        }
    }
    return 0;
}

/* Return the active disk mount index for a pointer into mounts[], or -1 for
 * temporary mount structs / the root RAM mount. */
static int active_disk_mount_index(const cfs_mount_t *m) {
    uintptr_t base = (uintptr_t)&mounts[0];
    uintptr_t p = (uintptr_t)m;
    if (p < base) return -1;
    uintptr_t diff = p - base;
    if (diff >= sizeof(mounts)) return -1;
    if (diff % sizeof(cfs_mount_t) != 0) return -1;
    int mid = (int)(diff / sizeof(cfs_mount_t));
    if (mid <= 0 || mid >= CFS_MAX_MOUNTS) return -1;
    if (!mounts[mid].used || !mounts[mid].is_disk) return -1;
    return mid;
}

static int disk_read_entry(const cfs_mount_t *m, uint32_t idx,
                           cfs_disk_entry_t *e) {
    if (!e || idx >= CFS_MAX_FILES) return -1;
    int mid = active_disk_mount_index(m);
    if (mid > 0) {
        kmemcpy(e, &g_tables[mid][idx], sizeof(*e));
        return 0;
    }
    uint64_t off = (uint64_t)m->sb.table_offset +
                   (uint64_t)idx * CFS_ENTRY_SIZE;
    return disk_read_bytes(m, off, e, CFS_ENTRY_SIZE);
}

static int disk_write_entry(const cfs_mount_t *m, uint32_t idx,
                            const cfs_disk_entry_t *e) {
    if (!e || idx >= CFS_MAX_FILES) return -1;
    uint64_t off = (uint64_t)m->sb.table_offset +
                   (uint64_t)idx * CFS_ENTRY_SIZE;
    if (disk_write_bytes(m, off, e, CFS_ENTRY_SIZE) != 0) return -1;
    int mid = active_disk_mount_index(m);
    if (mid > 0) kmemcpy(&g_tables[mid][idx], e, sizeof(*e));
    return 0;
}

static int disk_write_super(const cfs_mount_t *m) {
    return disk_write_bytes(m, 0, &m->sb, CFS_SUPER_SIZE);
}

static int super_layout_ok(const cfs_super_t *sb, uint64_t device_bytes,
                           uint32_t capacity) {
    if (!sb) return 0;
    if ((uint64_t)sb->total_size > device_bytes) return 0;
    if (sb->total_size > capacity) return 0;
    if (sb->file_count > CFS_MAX_FILES) return 0;
    if (sb->table_offset < CFS_SUPER_SIZE) return 0;
    if (sb->table_offset > sb->total_size) return 0;
    uint64_t full_table_end = (uint64_t)sb->table_offset +
                              (uint64_t)CFS_ENTRY_SIZE * CFS_MAX_FILES;
    if (full_table_end > sb->total_size) return 0;
    if (full_table_end > device_bytes) return 0;
    if (sb->data_offset < full_table_end) return 0;
    if (sb->data_offset > sb->total_size) return 0;
    return 1;
}

/* Safe on-disk entry path: absolute, no empty/"."/".." components, no
 * trailing slash, NUL terminated within CFS_MAX_NAME. */
static int cfs_disk_path_safe(const char *name) {
    if (!name || !entry_name_ok(name)) return 0;
    if (name[0] != '/') return 0;
    if (name[1] == '\0') return 0;
    const char *p = name + 1;
    while (*p) {
        const char *start = p;
        while (*p && *p != '/') p++;
        size_t clen = (size_t)(p - start);
        if (clen == 0) return 0;
        if (clen == 1 && start[0] == '.') return 0;
        if (clen == 2 && start[0] == '.' && start[1] == '.') return 0;
        if (*p == '/') {
            p++;
            if (*p == '\0') return 0;
        }
    }
    return 1;
}

static int join_mount_path(const char *mp, const char *rel, char *out,
                           size_t outcap) {
    size_t ml = kstrlen(mp);
    size_t rl = kstrlen(rel);
    if (ml + rl >= outcap) return -1;
    kmemcpy(out, mp, ml);
    kmemcpy(out + ml, rel, rl + 1);
    return 0;
}

/* Derive the on-disk entry name ("/foo") from a full namespace path
 * ("/ram/mnt/foo"). */
static int node_disk_name(const cfs_mount_t *m, const char *full, char *out,
                          size_t cap) {
    size_t ml = kstrlen(m->mountpoint);
    if (kstrncmp(full, m->mountpoint, ml) != 0) return -1;
    const char *rest = full + ml;
    if (rest[0] != '/' || rest[1] == '\0') return -1;
    size_t rl = kstrlen(rest);
    if (rl >= cap || rl >= CFS_MAX_NAME) return -1;
    kmemcpy(out, rest, rl + 1);
    return 0;
}

static int path_under(const char *path, const char *base) {
    size_t n = kstrlen(base);
    if (n == 0) return 0;
    if (kstrncmp(path, base, n) != 0) return 0;
    return path[n] == '/';
}

static int path_is_mount_root(const char *np) {
    if (kstrcmp(np, mountpoint) == 0) return 1;
    for (int i = 0; i < CFS_MAX_MOUNTS; i++) {
        if (mounts[i].used && kstrcmp(np, mounts[i].mountpoint) == 0)
            return 1;
    }
    return 0;
}
/* ------------------------------------------------------------------ */
/* Mounting                                                           */
/* ------------------------------------------------------------------ */

static int validate_disk_entries(const cfs_super_t *sb,
                                 const cfs_disk_entry_t *tbl,
                                 const char *mp_full) {
    size_t mp_len = kstrlen(mp_full);
    for (uint32_t i = 0; i < sb->file_count; i++) {
        const cfs_disk_entry_t *e = &tbl[i];
        if (e->name[0] == '\0') continue; /* unused entry slot */
        if (!cfs_disk_path_safe(e->name)) return 0;
        if (e->type != CFS_T_FILE && e->type != CFS_T_DIR) return 0;
        if ((uint64_t)e->offset > sb->total_size ||
            (uint64_t)e->size > sb->total_size - e->offset)
            return 0;
        if (e->size > 0 && e->offset < sb->data_offset) return 0;
        if (mp_len + kstrlen(e->name) >= CFS_MAX_NAME) return 0;
        for (uint32_t j = 0; j < i; j++) {
            if (tbl[j].name[0] != '\0' &&
                kstrcmp(tbl[j].name, e->name) == 0)
                return 0;
        }
    }
    return 1;
}

int cfs_mount(const uint8_t *image, size_t size, const char *mp) {
    if (!image || size < sizeof(cfs_super_t)) return -1;
    const cfs_super_t *sb = (const cfs_super_t*)image;
    if (sb->magic != CFS_MAGIC) return -2;
    if (sb->version != CFS_VERSION) return -3;
    if (sb->total_size > size) return -4;
    if (sb->file_count > CFS_MAX_FILES) return -5;
    if (sb->table_offset < sizeof(cfs_super_t) || sb->table_offset > size)
        return -5;
    uint64_t table_bytes = (uint64_t)sb->file_count * sizeof(cfs_disk_entry_t);
    if (table_bytes > size - sb->table_offset) return -5;
    uint64_t table_end = (uint64_t)sb->table_offset + table_bytes;
    if (table_end > sb->total_size) return -5;
    if (mp) {
        if (kstrlen(mp) >= sizeof(mountpoint)) return -1;
        kstrncpy(mountpoint, mp, sizeof(mountpoint));
    }

    const cfs_disk_entry_t *tbl = (const cfs_disk_entry_t*)(image + sb->table_offset);
    for (uint32_t i = 0; i < sb->file_count; i++) {
        const cfs_disk_entry_t *e = &tbl[i];
        if (!entry_name_ok(e->name)) return -6;
        if (e->type != CFS_T_FILE && e->type != CFS_T_DIR) return -6;
        if (e->offset > sb->total_size ||
            e->size > sb->total_size - e->offset) return -6;
    }

    g_image = image;
    g_image_size = size;
    node_count = 0;
    kmemset(nodes, 0, sizeof(nodes));
    kmemset(mounts, 0, sizeof(mounts));
    mounts[0].used = 1;
    mounts[0].is_disk = 0;
    kstrncpy(mounts[0].mountpoint, mountpoint,
             sizeof(mounts[0].mountpoint));

    if (!add_node(mountpoint, CFS_T_DIR, (uint16_t)0755, 0, 0, NULL, NULL, 0))
        return -7;

    size_t mp_len = kstrlen(mountpoint);
    for (uint32_t i = 0; i < sb->file_count; i++) {
        const cfs_disk_entry_t *e = &tbl[i];
        char full[CFS_MAX_NAME];
        if (e->name[0] == '/') {
            size_t nlen = kstrlen(e->name);
            if (mp_len + nlen >= sizeof(full)) return -6;
            kmemcpy(full, mountpoint, mp_len);
            kmemcpy(full + mp_len, e->name, nlen + 1);
        } else if (norm_path(e->name, full, sizeof(full)) != 0) {
            return -6;
        }

        /* Ensure implicit parent directories exist. */
        char tmp[CFS_MAX_NAME];
        kstrncpy(tmp, full, sizeof(tmp));
        for (int k = (int)kstrlen(tmp) - 1; k > (int)mp_len; k--) {
            if (tmp[k] == '/') {
                tmp[k] = 0;
                if (!find_node(tmp) &&
                    !add_node(tmp, CFS_T_DIR, (uint16_t)0755, 0, 0,
                              NULL, NULL, 0))
                    return -7;
            }
        }
        const uint8_t *data = image + e->offset;
        if (!add_node(full, e->type, e->perms, 0, e->size, data, NULL, 0))
            return -7;
    }
    return 0;
}

int cfs_mount_device(const char *device, const char *mp_arg) {
    if (!device || !device[0] || !mp_arg || !mp_arg[0])
        return SYS_MOUNT_EINVAL;

    size_t len = 0;
    while (len < 64 && device[len]) len++;
    if (len == 0 || len >= 64) return SYS_MOUNT_EINVAL;

    const char *name = device;
    size_t name_len = len;
    if (len >= 5 && kstrncmp(device, "/dev/", 5) == 0) {
        name = device + 5;
        name_len = len - 5;
    }
    if (name_len == 0) return SYS_MOUNT_EINVAL;

    char devname[32];
    if (name_len >= sizeof(devname)) return SYS_MOUNT_EINVAL;
    kmemcpy(devname, name, name_len);
    devname[name_len] = '\0';

    int idx = blk_find(devname);
    if (idx < 0) return SYS_MOUNT_ENODEV;
    blk_device_t *dev = blk_get(idx);
    if (!dev) return SYS_MOUNT_ENODEV;

    if (!dev->ops || !dev->ops->read_sectors || !dev->ops->write_sectors)
        return SYS_MOUNT_EINVAL;
    if (dev->sector_count == 0) return SYS_MOUNT_EINVAL;

    uint32_t ss = dev->sector_size;
    if (ss == 0 && dev->sector_size_shift > 0 && dev->sector_size_shift < 31)
        ss = 1u << dev->sector_size_shift;
    if (ss == 0) ss = 512;
    if (ss > CFS_SECTOR_BUF_MAX) return SYS_MOUNT_EINVAL;
    if (dev->sector_count > UINT64_MAX / (uint64_t)ss)
        return SYS_MOUNT_EINVAL;

    uint64_t device_bytes = dev->sector_count * (uint64_t)ss;
    uint32_t capacity = device_bytes > 0xFFFFFFFFULL ? 0xFFFFFFFFu
                                                     : (uint32_t)device_bytes;

    char np[CFS_MAX_NAME];
    if (norm_path(mp_arg, np, sizeof(np)) != 0) return SYS_MOUNT_EINVAL;
    if (kstrcmp(np, mountpoint) == 0) return SYS_MOUNT_EINVAL;

    /* No nesting inside a block-device mount. */
    for (int i = 1; i < CFS_MAX_MOUNTS; i++) {
        if (mounts[i].used && path_under(np, mounts[i].mountpoint))
            return SYS_MOUNT_EBUSY;
    }
    /* Already a mount point? */
    for (int i = 0; i < CFS_MAX_MOUNTS; i++) {
        if (mounts[i].used && kstrcmp(mounts[i].mountpoint, np) == 0)
            return SYS_MOUNT_EEXIST;
    }
    cfs_node_t *mnode = find_node_norm(np);
    if (!mnode) return SYS_MOUNT_ENOENT;
    if (mnode->type != CFS_T_DIR) return SYS_MOUNT_ENOTDIR;

    for (int i = 1; i < CFS_MAX_MOUNTS; i++) {
        if (mounts[i].used && kstrcmp(mounts[i].devname, devname) == 0)
            return SYS_MOUNT_EBUSY;
    }

    /* Mount point must be empty so we never shadow existing files. */
    for (int i = 0; i < node_count; i++) {
        if (!nodes[i].used || &nodes[i] == mnode) continue;
        if (path_under(nodes[i].name, np)) return SYS_MOUNT_EBUSY;
    }

    int mid = -1;
    for (int i = 1; i < CFS_MAX_MOUNTS; i++) {
        if (!mounts[i].used) { mid = i; break; }
    }
    if (mid < 0) return SYS_MOUNT_ENOMEM;

    /* Read and validate the superblock/table before touching global state. */
    cfs_mount_t tmp;
    kmemset(&tmp, 0, sizeof(tmp));
    kstrncpy(tmp.devname, devname, sizeof(tmp.devname));
    kstrncpy(tmp.mountpoint, np, sizeof(tmp.mountpoint));
    tmp.blk_idx = idx;
    tmp.sector_size = ss;
    tmp.device_bytes = device_bytes;
    tmp.capacity = capacity;

    if (disk_read_bytes(&tmp, 0, &tmp.sb, CFS_SUPER_SIZE) != 0)
        return SYS_MOUNT_EIO;
    if (tmp.sb.magic != CFS_MAGIC || tmp.sb.version != CFS_VERSION)
        return SYS_MOUNT_EINVAL;
    if (!super_layout_ok(&tmp.sb, device_bytes, capacity))
        return SYS_MOUNT_EIO;

    uint32_t fc = tmp.sb.file_count;
    kmemset(g_mount_tbl, 0, sizeof(g_mount_tbl));
    if (fc > 0) {
        uint32_t tbytes = fc * CFS_ENTRY_SIZE;
        if (disk_read_bytes(&tmp, tmp.sb.table_offset, g_mount_tbl, tbytes) != 0)
            return SYS_MOUNT_EIO;
    }
    if (!validate_disk_entries(&tmp.sb, g_mount_tbl, np))
        return SYS_MOUNT_EIO;

    /* Mutate global node state; roll back cleanly on failure. */
    int root_idx = (int)(mnode - nodes);
    int saved_mount_idx = nodes[root_idx].mount_idx;
    int saved_disk_entry = nodes[root_idx].disk_entry;
    uint32_t saved_disk_offset = nodes[root_idx].disk_offset;
    uint32_t saved_size = nodes[root_idx].size;
    const uint8_t *saved_data = nodes[root_idx].data;
    uint8_t *saved_overlay_data = nodes[root_idx].overlay_data;
    size_t saved_overlay_cap = nodes[root_idx].overlay_cap;
    int saved_overlay = nodes[root_idx].overlay;
    uint32_t saved_owner = nodes[root_idx].owner;
    nodes[root_idx].mount_idx = mid;
    nodes[root_idx].disk_entry = -1;
    nodes[root_idx].disk_offset = 0;
    nodes[root_idx].size = 0;
    nodes[root_idx].data = NULL;
    nodes[root_idx].overlay_data = NULL;
    nodes[root_idx].overlay_cap = 0;
    nodes[root_idx].overlay = 0;
    nodes[root_idx].owner = 0;

    size_t mp_len = kstrlen(np);
    int fail = 0;
    int fail_code = SYS_MOUNT_ENOMEM;
    for (uint32_t i = 0; i < fc && !fail; i++) {
        const cfs_disk_entry_t *e = &g_mount_tbl[i];
        if (e->name[0] == '\0') continue;

        char full[CFS_MAX_NAME];
        if (join_mount_path(np, e->name, full, sizeof(full)) != 0) {
            fail = 1; fail_code = SYS_MOUNT_EIO; break;
        }

        /* Ensure implicit parent directories exist. */
        char tmp_path[CFS_MAX_NAME];
        kstrncpy(tmp_path, full, sizeof(tmp_path));
        for (int k = (int)kstrlen(tmp_path) - 1; k > (int)mp_len; k--) {
            if (tmp_path[k] != '/') continue;
            tmp_path[k] = '\0';
            cfs_node_t *pn = find_node_norm(tmp_path);
            if (!pn) {
                if (!add_node_full(tmp_path, CFS_T_DIR, (uint16_t)0755, 0,
                                   0, NULL, NULL, 0, mid, -1, 0)) {
                    fail = 1; fail_code = SYS_MOUNT_ENOMEM; break;
                }
            } else if (pn->type != CFS_T_DIR) {
                fail = 1; fail_code = SYS_MOUNT_EIO; break;
            }
        }
        if (fail) break;

        cfs_node_t *ex = find_node_norm(full);
        if (ex) {
            /* An earlier entry caused this directory to be created as an
             * implicit parent; adopt the explicit entry's metadata. */
            if (ex->mount_idx == mid && ex->type == CFS_T_DIR &&
                e->type == CFS_T_DIR && ex->disk_entry < 0) {
                ex->disk_entry = (int)i;
                ex->perms = e->perms;
                ex->size = e->size;
                ex->disk_offset = e->offset;
                ex->owner = 0;
            } else {
                fail = 1; fail_code = SYS_MOUNT_EIO; break;
            }
        } else {
            if (!add_node_full(full, e->type, e->perms, 0, e->size,
                               NULL, NULL, 0, mid, (int)i, e->offset)) {
                fail = 1; fail_code = SYS_MOUNT_ENOMEM; break;
            }
        }
    }

    if (fail) {
        for (int i = 0; i < node_count; i++) {
            if (i != root_idx && nodes[i].used && nodes[i].mount_idx == mid)
                kmemset(&nodes[i], 0, sizeof(nodes[i]));
        }
        nodes[root_idx].mount_idx = saved_mount_idx;
        nodes[root_idx].disk_entry = saved_disk_entry;
        nodes[root_idx].disk_offset = saved_disk_offset;
        nodes[root_idx].size = saved_size;
        nodes[root_idx].data = saved_data;
        nodes[root_idx].overlay_data = saved_overlay_data;
        nodes[root_idx].overlay_cap = saved_overlay_cap;
        nodes[root_idx].overlay = saved_overlay;
        nodes[root_idx].owner = saved_owner;
        trim_nodes();
        return fail_code;
    }

    kmemcpy(&mounts[mid], &tmp, sizeof(tmp));
    mounts[mid].used = 1;
    mounts[mid].is_disk = 1;
    kmemcpy(g_tables[mid], g_mount_tbl, sizeof(g_mount_tbl));
    kprintf("[FS] CFS: mounted %s at %s\n", mounts[mid].devname,
            mounts[mid].mountpoint);
    return SYS_MOUNT_OK;
}

static void mountinfo_append(char *buf, size_t cap, size_t *pos,
                             const char *s) {
    while (*s && *pos + 1 < cap) buf[(*pos)++] = *s++;
}

int cfs_mountinfo(char *buf, size_t cap) {
    if (!buf || cap == 0) return -1;
    size_t pos = 0;
    mountinfo_append(buf, cap, &pos, "cfs on /ram type cfs (rw)\n");
    for (int i = 1; i < CFS_MAX_MOUNTS; i++) {
        if (!mounts[i].used || !mounts[i].is_disk) continue;
        mountinfo_append(buf, cap, &pos, "cfs on ");
        mountinfo_append(buf, cap, &pos, mounts[i].mountpoint);
        mountinfo_append(buf, cap, &pos, " type cfs (rw)\n");
    }
    buf[pos] = '\0';
    return (int)pos;
}
/* ------------------------------------------------------------------ */
/* Filesystem operations                                              */
/* ------------------------------------------------------------------ */

cfs_node_t *cfs_open(const char *path) { return find_node(path); }

int cfs_read(cfs_node_t *node, void *buf, size_t size, size_t offset) {
    if (!node || node->type != CFS_T_FILE) return -1;
    if (offset >= node->size) return 0;
    size_t avail = node->size - offset;
    if (size > avail) size = avail;
    if (size == 0) return 0;
    if (!buf) return -1;
    if (node->mount_idx > 0) {
        if (node->mount_idx >= CFS_MAX_MOUNTS) return -1;
        cfs_mount_t *m = &mounts[node->mount_idx];
        if (!m->used || !m->is_disk) return -1;
        uint64_t off = (uint64_t)node->disk_offset + (uint64_t)offset;
        if (disk_read_bytes(m, off, buf, (uint32_t)size) != 0) return -1;
        return (int)size;
    }
    const uint8_t *src = node->overlay ? node->overlay_data : node->data;
    if (!src) return -1;
    kmemcpy(buf, src + offset, size);
    return (int)size;
}

int cfs_read_file(const char *path, void *buf, size_t max_size) {
    cfs_node_t *n = find_node(path);
    if (!n || n->type != CFS_T_FILE) return -1;
    size_t to_copy = n->size;
    if (to_copy > max_size) to_copy = max_size;
    if (to_copy == 0) return 0; /* empty file has no backing data */
    if (!buf) return -1;
    if (n->mount_idx > 0) {
        if (n->mount_idx >= CFS_MAX_MOUNTS) return -1;
        cfs_mount_t *m = &mounts[n->mount_idx];
        if (!m->used || !m->is_disk) return -1;
        if (disk_read_bytes(m, n->disk_offset, buf,
                            (uint32_t)to_copy) != 0)
            return -1;
        return (int)to_copy;
    }
    const uint8_t *src = n->overlay ? n->overlay_data : n->data;
    if (!src) return -1;
    kmemcpy(buf, src, to_copy);
    return (int)to_copy;
}

int cfs_exists(const char *path) { return find_node(path) != NULL; }
int cfs_is_dir(const char *path) { cfs_node_t *n = find_node(path); return n && n->type == CFS_T_DIR; }
uint32_t cfs_file_size(const char *path) { cfs_node_t *n = find_node(path); return n ? n->size : 0; }
uint16_t cfs_perms(const char *path) { cfs_node_t *n = find_node(path); return n ? n->perms : 0; }

/* Permission check for one node: CAP_SYS_ADMIN (uid 0 + capability) bypasses.
 * The owner class applies only to non-root owners; uid 0 without capabilities
 * falls back to the other bits. */
static int node_access(const cfs_node_t *n, int mode) {
    if (!n) return -1;
    if (proc_has_cap(CAP_SYS_ADMIN)) return 0;
    uint32_t uid = proc_getuid();
    uint16_t bits;
    if (uid != 0 && n->owner == uid) bits = (uint16_t)((n->perms >> 6) & 7);
    else bits = (uint16_t)(n->perms & 7);
    return ((bits & (uint16_t)mode) == (uint16_t)mode) ? 0 : -2;
}

/* 0 allowed, -1 missing, -2 denied. */
int cfs_access(const char *path, int mode) {
    cfs_node_t *n = find_node(path);
    if (!n) return -1;
    return node_access(n, mode);
}

/* Access check on the parent directory of path (or on the mount root when
 * path is the root itself). 0 allowed, -1 missing/not dir, -2 denied. */
int cfs_access_parent(const char *path, int mode) {
    char np[CFS_MAX_NAME];
    if (norm_path(path, np, sizeof(np)) != 0) return -1;
    if (kstrcmp(np, mountpoint) == 0) {
        cfs_node_t *root = find_node_norm(np);
        return root ? node_access(root, mode) : -1;
    }
    int slash = -1;
    for (int i = (int)kstrlen(np) - 1; i >= 0; i--) {
        if (np[i] == '/') { slash = i; break; }
    }
    if (slash <= 0) return -1;
    np[slash] = '\0';
    cfs_node_t *pn = find_node_norm(np);
    if (!pn || pn->type != CFS_T_DIR) return -1;
    return node_access(pn, mode);
}

static int parent_path(const char *np, char *parent, size_t cap) {
    if (kstrcmp(np, mountpoint) == 0) return -1;
    int slash = -1;
    for (int i = (int)kstrlen(np) - 1; i >= 0; i--) {
        if (np[i] == '/') { slash = i; break; }
    }
    if (slash <= 0) return -1;
    size_t plen = (size_t)slash;
    if (plen >= cap) return -1;
    kmemcpy(parent, np, plen);
    parent[plen] = '\0';
    return 0;
}

static int disk_create_node(const char *np, const char *parent, uint8_t type,
                            uint16_t perms) {
    cfs_node_t *pn = find_node_norm(parent);
    if (!pn || pn->type != CFS_T_DIR) return -2;
    int mid = pn->mount_idx;
    if (mid <= 0 || mid >= CFS_MAX_MOUNTS || !mounts[mid].used ||
        !mounts[mid].is_disk)
        return -1;
    cfs_mount_t *m = &mounts[mid];

    char rel[CFS_MAX_NAME];
    if (node_disk_name(m, np, rel, sizeof(rel)) != 0) return -4;
    if (!cfs_disk_path_safe(rel)) return -4;

    int slot = -1;
    for (uint32_t i = 0; i < CFS_MAX_FILES; i++) {
        cfs_disk_entry_t t;
        if (disk_read_entry(m, i, &t) != 0) return -1;
        if (t.name[0] == '\0') {
            if (slot < 0) slot = (int)i;
        } else if (kstrcmp(t.name, rel) == 0) {
            return -3;
        }
    }
    if (slot < 0) return -1;
    if (!have_free_node_slot()) return -1;

    cfs_disk_entry_t e;
    kmemset(&e, 0, sizeof(e));
    kstrncpy(e.name, rel, sizeof(e.name));
    e.offset = m->sb.data_offset;
    e.size = 0;
    e.type = type;
    e.perms = perms;
    e.reserved = 0;
    e.checksum = fnv1a(NULL, 0);

    if (disk_write_entry(m, (uint32_t)slot, &e) != 0) return -1;

    uint32_t old_fc = m->sb.file_count;
    if ((uint32_t)(slot + 1) > old_fc) {
        m->sb.file_count = (uint32_t)(slot + 1);
        if (disk_write_super(m) != 0) {
            m->sb.file_count = old_fc;
            cfs_disk_entry_t z;
            kmemset(&z, 0, sizeof(z));
            (void)disk_write_entry(m, (uint32_t)slot, &z);
            return -1;
        }
    }
    (void)blk_flush(m->devname);

    cfs_node_t *n = add_node_full(np, type, perms, 0, 0, NULL, NULL, 0,
                                  mid, slot, e.offset);
    if (!n) return -1;
    return 0;
}

int cfs_create_file(const char *path) {
    char np[CFS_MAX_NAME];
    if (norm_path(path, np, sizeof(np)) != 0) return -4;
    if (find_node_norm(np)) return -3;

    char parent[CFS_MAX_NAME];
    if (parent_path(np, parent, sizeof(parent)) != 0) return -2;
    cfs_node_t *pn = find_node_norm(parent);
    if (!pn || pn->type != CFS_T_DIR) return -2;
    if (node_access(pn, 3) != 0) return -5;
    if (pn->mount_idx > 0)
        return disk_create_node(np, parent, CFS_T_FILE, (uint16_t)0644);
    cfs_node_t *n = add_node(np, CFS_T_FILE, (uint16_t)0644, proc_getuid(),
                             0, NULL, NULL, 1);
    return n ? 0 : -1;
}

int cfs_mkdir(const char *path) {
    char np[CFS_MAX_NAME];
    if (norm_path(path, np, sizeof(np)) != 0) return -4;
    if (find_node_norm(np)) return -3;

    char parent[CFS_MAX_NAME];
    if (parent_path(np, parent, sizeof(parent)) != 0) return -2;
    cfs_node_t *pn = find_node_norm(parent);
    if (!pn || pn->type != CFS_T_DIR) return -2;
    if (node_access(pn, 3) != 0) return -5;
    if (pn->mount_idx > 0)
        return disk_create_node(np, parent, CFS_T_DIR, (uint16_t)0755);
    cfs_node_t *n = add_node(np, CFS_T_DIR, (uint16_t)0755, proc_getuid(),
                             0, NULL, NULL, 1);
    return n ? 0 : -1;
}

static int disk_write_node(cfs_node_t *n, const void *buf, size_t size) {
    int mid = n->mount_idx;
    if (mid <= 0 || mid >= CFS_MAX_MOUNTS || !mounts[mid].used ||
        !mounts[mid].is_disk)
        return -1;
    cfs_mount_t *m = &mounts[mid];
    if (n->disk_entry < 0 || n->disk_entry >= CFS_MAX_FILES) return -2;
    if (size > 0 && !buf) return -2;

    cfs_disk_entry_t e;
    if (disk_read_entry(m, (uint32_t)n->disk_entry, &e) != 0) return -2;
    if (e.name[0] == '\0' || e.type != CFS_T_FILE) return -2;

    /* Append new data after the end of all currently used data space. */
    uint64_t data_off = m->sb.data_offset;
    for (uint32_t i = 0; i < CFS_MAX_FILES; i++) {
        cfs_disk_entry_t t;
        if (disk_read_entry(m, i, &t) != 0) return -2;
        if (t.name[0] == '\0') continue;
        uint64_t end = (uint64_t)t.offset + (uint64_t)t.size;
        if (end > data_off) data_off = end;
    }
    if (data_off > 0xFFFFFFFFULL) return -2;
    if ((uint64_t)size > 0xFFFFFFFFULL - data_off) return -2;
    uint64_t new_end = data_off + (uint64_t)size;
    if (new_end > (uint64_t)m->capacity) return -2;

    uint32_t checksum = fnv1a((const uint8_t *)buf, size);
    if (size > 0) {
        if (disk_write_bytes(m, data_off, buf, (uint32_t)size) != 0)
            return -2;
    }

    uint32_t old_total = m->sb.total_size;
    uint32_t new_total = old_total;
    if (new_end > (uint64_t)new_total) new_total = (uint32_t)new_end;
    if (new_total != old_total) {
        m->sb.total_size = new_total;
        if (disk_write_super(m) != 0) {
            m->sb.total_size = old_total;
            return -2;
        }
    }

    e.offset = (uint32_t)data_off;
    e.size = (uint32_t)size;
    e.checksum = checksum;
    if (disk_write_entry(m, (uint32_t)n->disk_entry, &e) != 0) return -2;
    if (disk_write_super(m) != 0) return -2;
    (void)blk_flush(m->devname);

    n->size = (uint32_t)size;
    n->disk_offset = (uint32_t)data_off;
    n->data = NULL;
    n->overlay = 0;
    return (int)size;
}

int cfs_write_file(const char *path, const void *buf, size_t size) {
    cfs_node_t *n = find_node(path);
    if (!n) {
        int rc = cfs_create_file(path);
        if (rc != 0) {
            if (rc == -5) return -5;
            if (rc == -2) return -2;
            return -1;
        }
        n = find_node(path);
    } else {
        int ar = node_access(n, 2);
        if (ar == -1) return -1;
        if (ar != 0) return -5;
    }
    if (!n || n->type != CFS_T_FILE) return -1;
    if (size > 0xFFFFFFFEu || size > 0x7FFFFFFEu) return -2;

    if (n->mount_idx > 0) return disk_write_node(n, buf, size);

    /* Reuse an existing overlay allocation when it is large enough, and do
     * not touch the old contents until the new data is ready. */
    if (n->overlay && n->overlay_data && n->overlay_cap >= size + 1) {
        kmemcpy(n->overlay_data, buf, size);
        n->overlay_data[size] = 0;
    } else {
        uint8_t *data = (uint8_t*)kmalloc(size + 1);
        if (!data) return -2;
        kmemcpy(data, buf, size);
        data[size] = 0;
        if (n->overlay_data) kfree(n->overlay_data);
        n->overlay_data = data;
        n->overlay_cap = size + 1;
    }
    n->data = NULL;
    n->size = (uint32_t)size;
    n->overlay = 1;
    return (int)size;
}
int cfs_unlink(const char *path) {
    char np[CFS_MAX_NAME];
    if (norm_path(path, np, sizeof(np)) != 0) return -4;
    if (path_is_mount_root(np)) return -5; /* never remove a mount root */
    cfs_node_t *n = find_node_norm(np);
    if (!n) return -1;

    int ar = cfs_access_parent(np, 3);
    if (ar == -1) return -1;
    if (ar != 0) return -5;

    if (n->type == CFS_T_DIR) {
        /* only remove if empty */
        size_t pl = kstrlen(n->name);
        for (int i = 0; i < node_count; i++) {
            if (!nodes[i].used || &nodes[i] == n) continue;
            if (kstrncmp(nodes[i].name, n->name, pl) == 0 &&
                nodes[i].name[pl] == '/')
                return -2;
        }
    }

    int mid = n->mount_idx;
    if (mid > 0 && mid < CFS_MAX_MOUNTS && mounts[mid].used &&
        mounts[mid].is_disk) {
        cfs_mount_t *m = &mounts[mid];
        if (n->disk_entry >= 0 && n->disk_entry < CFS_MAX_FILES) {
            uint32_t idx = (uint32_t)n->disk_entry;
            cfs_disk_entry_t z;
            kmemset(&z, 0, sizeof(z));
            if (disk_write_entry(m, idx, &z) != 0) return -1;

            int highest = -1;
            for (uint32_t i = 0; i < CFS_MAX_FILES; i++) {
                cfs_disk_entry_t t;
                if (disk_read_entry(m, i, &t) != 0) return -1;
                if (t.name[0] != '\0') highest = (int)i;
            }
            uint32_t new_fc = (uint32_t)(highest + 1);
            if (new_fc < m->sb.file_count) {
                uint32_t old_fc = m->sb.file_count;
                m->sb.file_count = new_fc;
                if (disk_write_super(m) != 0) {
                    m->sb.file_count = old_fc;
                    return -1;
                }
            }
            (void)blk_flush(m->devname);
        }
    }

    if (n->overlay_data) kfree(n->overlay_data);
    kmemset(n, 0, sizeof(*n));
    trim_nodes();
    return 0;
}

int cfs_rename(const char *old_path, const char *new_path) {
    char old[CFS_MAX_NAME];
    if (norm_path(old_path, old, sizeof(old)) != 0) return -4;
    cfs_node_t *n = find_node_norm(old);
    if (!n) return -1;
    if (path_is_mount_root(old)) return -5;

    char np[CFS_MAX_NAME];
    if (norm_path(new_path, np, sizeof(np)) != 0) return -4;
    if (path_is_mount_root(np)) return -5;
    if (find_node_norm(np)) return -2; /* destination already exists */

    int ar = cfs_access_parent(old, 3);
    if (ar == -2) return -5;
    if (ar != 0) return -1;
    ar = cfs_access_parent(np, 3);
    if (ar == -2) return -5;
    if (ar != 0) return -3; /* destination parent missing or not a directory */

    size_t oldl = kstrlen(old);
    /* Refuse to move a directory inside itself. */
    if (kstrncmp(np, old, oldl) == 0 && np[oldl] == '/') return -5;

    char new_parent[CFS_MAX_NAME];
    if (parent_path(np, new_parent, sizeof(new_parent)) != 0) return -3;
    cfs_node_t *npn = find_node_norm(new_parent);
    if (!npn || npn->type != CFS_T_DIR) return -3;
    int mid = n->mount_idx;
    if (npn->mount_idx != mid) return -5; /* no cross-mount rename */

    /* Validate every affected path before changing any of them. */
    for (int i = 0; i < node_count; i++) {
        if (!nodes[i].used) continue;
        if (kstrncmp(nodes[i].name, old, oldl) != 0) continue;
        if (nodes[i].name[oldl] != 0 && nodes[i].name[oldl] != '/') continue;
        if (nodes[i].mount_idx != mid) return -5;
        const char *rest = nodes[i].name + oldl;
        if (kstrlen(np) + kstrlen(rest) >= CFS_MAX_NAME) return -4;
        if (mid > 0 && mid < CFS_MAX_MOUNTS && mounts[mid].used &&
            mounts[mid].is_disk) {
            char full[CFS_MAX_NAME];
            size_t a = kstrlen(np), b = kstrlen(rest);
            kmemcpy(full, np, a);
            kmemcpy(full + a, rest, b + 1);
            char rel[CFS_MAX_NAME];
            if (node_disk_name(&mounts[mid], full, rel, sizeof(rel)) != 0)
                return -4;
            if (!cfs_disk_path_safe(rel)) return -4;
        }
    }

    /* Persist renamed on-disk entries first (if any), then update nodes. */
    if (mid > 0 && mid < CFS_MAX_MOUNTS && mounts[mid].used &&
        mounts[mid].is_disk) {
        cfs_mount_t *m = &mounts[mid];
        for (int i = 0; i < node_count; i++) {
            if (!nodes[i].used) continue;
            if (kstrncmp(nodes[i].name, old, oldl) != 0) continue;
            if (nodes[i].name[oldl] != 0 && nodes[i].name[oldl] != '/')
                continue;
            if (nodes[i].disk_entry < 0) continue;
            char full[CFS_MAX_NAME];
            const char *rest = nodes[i].name + oldl;
            size_t a = kstrlen(np), b = kstrlen(rest);
            kmemcpy(full, np, a);
            kmemcpy(full + a, rest, b + 1);
            char rel[CFS_MAX_NAME];
            if (node_disk_name(m, full, rel, sizeof(rel)) != 0) return -1;
            cfs_disk_entry_t e;
            if (disk_read_entry(m, (uint32_t)nodes[i].disk_entry, &e) != 0)
                return -1;
            kmemset(e.name, 0, sizeof(e.name));
            kstrncpy(e.name, rel, sizeof(e.name));
            if (disk_write_entry(m, (uint32_t)nodes[i].disk_entry, &e) != 0)
                return -1;
        }
        (void)blk_flush(m->devname);
    }

    /* Rewrite the node and, for directories, every descendant path. */
    for (int i = 0; i < node_count; i++) {
        if (!nodes[i].used) continue;
        if (kstrncmp(nodes[i].name, old, oldl) != 0) continue;
        if (nodes[i].name[oldl] != 0 && nodes[i].name[oldl] != '/') continue;
        const char *rest = nodes[i].name + oldl;
        char full[CFS_MAX_NAME];
        size_t a = kstrlen(np), b = kstrlen(rest);
        kmemcpy(full, np, a);
        kmemcpy(full + a, rest, b + 1);
        kstrncpy(nodes[i].name, full, sizeof(nodes[i].name));
    }
    return 0;
}

static int path_parent_match(const char *child, const char *dir) {
    size_t dl = kstrlen(dir);
    if (kstrncmp(child, dir, dl) != 0) return 0;
    if (child[dl] != '/') return 0;
    const char *rest = child + dl + 1;
    if (!*rest) return 0;
    for (const char *p = rest; *p; p++) if (*p == '/') return 0;
    return 1;
}

/* Returns entry count, -1 if missing/not a directory, -2 if denied. */
int cfs_list_dir(const char *path, cfs_list_cb cb, void *ctx) {
    if (!cb) return -1;
    char d[CFS_MAX_NAME];
    if (norm_path(path, d, sizeof(d)) != 0) return -1;
    cfs_node_t *dir = find_node_norm(d);
    if (!dir || dir->type != CFS_T_DIR) return -1;
    if (node_access(dir, 4) != 0) return -2;
    int count = 0;
    for (int i = 0; i < node_count; i++) {
        if (!nodes[i].used) continue;
        if (path_parent_match(nodes[i].name, d)) {
            const char *base = nodes[i].name;
            for (const char *p = nodes[i].name; *p; p++) if (*p == '/') base = p + 1;
            cb(base, nodes[i].type == CFS_T_DIR, nodes[i].size,
               nodes[i].perms, ctx);
            count++;
        }
    }
    return count;
}

int cfs_verify_integrity(void) {
    if (!g_image) return -1;
    const cfs_super_t *sb = (const cfs_super_t*)g_image;
    if (sb->magic != CFS_MAGIC || sb->version != CFS_VERSION) return -2;
    if (sb->total_size > g_image_size) return -5;
    if (sb->file_count > CFS_MAX_FILES) return -5;
    if (sb->table_offset < sizeof(cfs_super_t) || sb->table_offset > g_image_size)
        return -5;
    uint64_t table_bytes = (uint64_t)sb->file_count * sizeof(cfs_disk_entry_t);
    if (table_bytes > g_image_size - sb->table_offset) return -5;
    const cfs_disk_entry_t *tbl = (const cfs_disk_entry_t*)(g_image + sb->table_offset);
    for (uint32_t i = 0; i < sb->file_count; i++) {
        const cfs_disk_entry_t *e = &tbl[i];
        if (!entry_name_ok(e->name)) return -3;
        if (e->offset > sb->total_size ||
            e->size > sb->total_size - e->offset) return -3;
        uint32_t sum = fnv1a(g_image + e->offset, e->size);
        if (sum != e->checksum) return -4;
    }

    for (int mi = 1; mi < CFS_MAX_MOUNTS; mi++) {
        if (!mounts[mi].used || !mounts[mi].is_disk) continue;
        cfs_mount_t tmp;
        kmemset(&tmp, 0, sizeof(tmp));
        kstrncpy(tmp.devname, mounts[mi].devname, sizeof(tmp.devname));
        kstrncpy(tmp.mountpoint, mounts[mi].mountpoint,
                 sizeof(tmp.mountpoint));
        tmp.sector_size = mounts[mi].sector_size;
        tmp.device_bytes = mounts[mi].device_bytes;
        tmp.capacity = mounts[mi].capacity;
        if (disk_read_bytes(&tmp, 0, &tmp.sb, CFS_SUPER_SIZE) != 0)
            return -5;
        if (tmp.sb.magic != CFS_MAGIC || tmp.sb.version != CFS_VERSION)
            return -2;
        if (!super_layout_ok(&tmp.sb, tmp.device_bytes, tmp.capacity))
            return -5;

        for (uint32_t i = 0; i < tmp.sb.file_count; i++) {
            cfs_disk_entry_t e;
            uint64_t eoff = (uint64_t)tmp.sb.table_offset +
                            (uint64_t)i * CFS_ENTRY_SIZE;
            if (disk_read_bytes(&tmp, eoff, &e, CFS_ENTRY_SIZE) != 0)
                return -5;
            if (e.name[0] == '\0') continue;
            if (!cfs_disk_path_safe(e.name)) return -3;
            if (e.type != CFS_T_FILE && e.type != CFS_T_DIR) return -3;
            if ((uint64_t)e.offset > tmp.sb.total_size ||
                (uint64_t)e.size > tmp.sb.total_size - e.offset)
                return -3;
            uint32_t h = 2166136261u;
            uint32_t pos = 0;
            while (pos < e.size) {
                uint32_t chunk = e.size - pos;
                if (chunk > (uint32_t)sizeof(g_verify_chunk))
                    chunk = (uint32_t)sizeof(g_verify_chunk);
                if (disk_read_bytes(&tmp, (uint64_t)e.offset + pos,
                                    g_verify_chunk, chunk) != 0)
                    return -5;
                for (uint32_t j = 0; j < chunk; j++) {
                    h ^= g_verify_chunk[j];
                    h *= 16777619u;
                }
                pos += chunk;
            }
            if (h != e.checksum) return -4;
        }
    }
    return 0;
}

int cfs_format_device(const char *device) {
    if (!device || !device[0]) return SYS_MKFS_EINVAL;

    /* Bounded length scan so short/overlong inputs are handled safely. */
    size_t len = 0;
    while (len < 64 && device[len]) len++;
    if (len == 0 || len >= 64) return SYS_MKFS_EINVAL;

    const char *name = device;
    size_t name_len = len;
    if (len >= 5 && kstrncmp(device, "/dev/", 5) == 0) {
        name = device + 5;
        name_len = len - 5;
    }
    if (name_len == 0) return SYS_MKFS_EINVAL;

    char devname[sizeof(((blk_device_t *)0)->name)];
    if (name_len >= sizeof(devname)) return SYS_MKFS_EINVAL;
    kmemcpy(devname, name, name_len);
    devname[name_len] = '\0';

    int idx = blk_find(devname);
    if (idx < 0) return SYS_MKFS_ENODEV;
    blk_device_t *dev = blk_get(idx);
    if (!dev) return SYS_MKFS_ENODEV;
    if (!dev->ops || !dev->ops->write_sectors) return SYS_MKFS_EINVAL;
    if (dev->sector_count == 0) return SYS_MKFS_EINVAL;

    uint32_t sector_size = dev->sector_size;
    if (sector_size == 0 && dev->sector_size_shift > 0 &&
        dev->sector_size_shift < 31) {
        sector_size = 1u << dev->sector_size_shift;
    }
    if (sector_size == 0) sector_size = 512;
    if (sector_size > 65536 ||
        sector_size < (uint32_t)sizeof(cfs_super_t))
        return SYS_MKFS_EINVAL;

    if (dev->sector_count > UINT64_MAX / (uint64_t)sector_size)
        return SYS_MKFS_EINVAL;
    uint64_t total_bytes = dev->sector_count * (uint64_t)sector_size;
    if (total_bytes < (uint64_t)CFS_MIN_DEVICE_SIZE) return SYS_MKFS_ENOSPC;

    cfs_super_t sb;
    kmemset(&sb, 0, sizeof(sb));
    sb.magic = CFS_MAGIC;
    sb.version = CFS_VERSION;
    sb.total_size = total_bytes > 0xFFFFFFFFULL ? 0xFFFFFFFFu
                                                 : (uint32_t)total_bytes;
    sb.file_count = 0;
    sb.table_offset = CFS_TABLE_OFFSET;
    sb.data_offset = CFS_DATA_OFFSET;
    sb.reserved[0] = 0;
    sb.reserved[1] = 0;

    blk_dma_t dma;
    if (blk_dma_alloc((size_t)sector_size, &dma) != 0)
        return SYS_MKFS_ENOMEM;

    uint64_t meta_sectors =
        ((uint64_t)CFS_DATA_OFFSET + (uint64_t)sector_size - 1) /
        (uint64_t)sector_size;
    for (uint64_t lba = 0; lba < meta_sectors; lba++) {
        kmemset(dma.virt, 0, (size_t)sector_size);
        if (lba == 0) kmemcpy(dma.virt, &sb, sizeof(sb));
        if (blk_write(dev->name, lba, (const uint8_t *)dma.virt, 1) != 0) {
            blk_dma_free(&dma);
            return SYS_MKFS_EIO;
        }
    }

    /* Best-effort cache flush: some drivers (e.g. VirtIO) do not implement
     * a usable flush command, but the metadata writes above already succeeded. */
    (void)blk_flush(dev->name);
    blk_dma_free(&dma);

    kprintf("[FS] CFS: formatted %s (%u-byte sectors, %llu bytes)\n",
            dev->name, sector_size, (unsigned long long)total_bytes);
    return SYS_MKFS_OK;
}
