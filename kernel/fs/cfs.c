#include "kernel.h"
#include "cfs.h"

/*
 * CFS: simple read-only image format with an in-memory RAM overlay for
 * creates/writes. The image is the base layer (mounted at /ram), and
 * overlay entries shadow/extend it.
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
} cfs_node_t;

#define CFS_MAX_NODES (CFS_MAX_FILES * 2)
static cfs_node_t nodes[CFS_MAX_NODES];
static int node_count = 0;
static char mountpoint[32] = "/ram";
static const uint8_t *g_image = NULL;
static size_t g_image_size = 0;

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

static cfs_node_t *add_node(const char *path, uint8_t type, uint16_t perms,
                            uint32_t owner, uint32_t size, const uint8_t *data,
                            uint8_t *odata, int overlay) {
    char np[CFS_MAX_NAME];
    if (norm_path(path, np, sizeof(np)) != 0) return NULL;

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
    kstrncpy(n->name, np, sizeof(n->name));
    n->type = type;
    n->perms = perms;
    n->owner = owner;
    n->size = size;
    n->data = data;
    n->overlay_data = odata;
    n->overlay = overlay;
    n->used = 1;
    return n;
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
                    !add_node(tmp, CFS_T_DIR, (uint16_t)0755, 0, 0, NULL, NULL, 0))
                    return -7;
            }
        }
        const uint8_t *data = image + e->offset;
        if (!add_node(full, e->type, e->perms, 0, e->size, data, NULL, 0))
            return -7;
    }
    return 0;
}

cfs_node_t *cfs_open(const char *path) { return find_node(path); }

int cfs_read(cfs_node_t *node, void *buf, size_t size, size_t offset) {
    if (!node || node->type != CFS_T_FILE) return -1;
    if (offset >= node->size) return 0;
    size_t avail = node->size - offset;
    if (size > avail) size = avail;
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

int cfs_create_file(const char *path) {
    char np[CFS_MAX_NAME];
    if (norm_path(path, np, sizeof(np)) != 0) return -4;
    if (find_node_norm(np)) return -3;

    char parent[CFS_MAX_NAME];
    if (parent_path(np, parent, sizeof(parent)) != 0) return -2;
    cfs_node_t *pn = find_node_norm(parent);
    if (!pn || pn->type != CFS_T_DIR) return -2;
    if (node_access(pn, 3) != 0) return -5;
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
    cfs_node_t *n = add_node(np, CFS_T_DIR, (uint16_t)0755, proc_getuid(),
                             0, NULL, NULL, 1);
    return n ? 0 : -1;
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
    if (kstrcmp(np, mountpoint) == 0) return -5; /* never remove the mount root */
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
            if (kstrncmp(nodes[i].name, n->name, pl) == 0 && nodes[i].name[pl] == '/')
                return -2;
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
    if (kstrcmp(old, mountpoint) == 0) return -5;

    char np[CFS_MAX_NAME];
    if (norm_path(new_path, np, sizeof(np)) != 0) return -4;
    if (kstrcmp(np, mountpoint) == 0) return -5;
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

    /* Validate every affected path before changing any of them. */
    for (int i = 0; i < node_count; i++) {
        if (!nodes[i].used) continue;
        if (kstrncmp(nodes[i].name, old, oldl) != 0) continue;
        if (nodes[i].name[oldl] != 0 && nodes[i].name[oldl] != '/') continue;
        const char *rest = nodes[i].name + oldl;
        if (kstrlen(np) + kstrlen(rest) >= CFS_MAX_NAME) return -4;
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
