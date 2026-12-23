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
    uint32_t size;
    const uint8_t *data; /* for base image */
    uint8_t *overlay_data; /* for ram overlay */
    int overlay;
    int used;
} cfs_node_t;

static cfs_node_t nodes[CFS_MAX_FILES * 2];
static int node_count = 0;
static char mountpoint[32] = "/ram";
static const uint8_t *g_image = NULL;
static size_t g_image_size = 0;

static uint32_t fnv1a(const uint8_t *data, size_t len) {
    uint32_t h = 2166136261u;
    for (size_t i = 0; i < len; i++) { h ^= data[i]; h *= 16777619u; }
    return h;
}

static void norm_path(const char *in, char *out, size_t outsz) {
    /* ensure leading /ram prefix handling: accept /ram/..., or /... as inside ram */
    const char *p = in;
    if (!p || !*p) { kstrncpy(out, "/ram", outsz); return; }
    /* if path starts with /ram, keep; if starts with /, map to /ram + ... */
    if (kstrncmp(p, "/ram", 4) == 0 && (p[4] == 0 || p[4] == '/')) {
        kstrncpy(out, p, outsz);
    } else if (p[0] == '/') {
        /* /foo -> /ram/foo */
        size_t m = kstrlen(mountpoint);
        kstrncpy(out, mountpoint, outsz);
        if (outsz > m + 1) {
            size_t i = m; 
            /* avoid double slash */
            if (p[0] == '/' && m > 0 && out[m-1] == '/') p++;
            while (*p && i + 1 < outsz) out[i++] = *p++;
            out[i] = 0;
        }
    } else {
        /* relative -> /ram/<p> */
        size_t m = kstrlen(mountpoint);
        kstrncpy(out, mountpoint, outsz);
        if (m + 1 < outsz) { out[m] = '/'; out[m+1] = 0; }
        size_t i = kstrlen(out);
        while (*p && i + 1 < outsz) out[i++] = *p++;
        out[i] = 0;
    }
    /* strip trailing slash except root /ram */
    size_t l = kstrlen(out);
    while (l > 5 && out[l-1] == '/') { out[l-1] = 0; l--; }
    if (out[0] == 0) kstrcpy(out, "/ram");
}

static cfs_node_t *find_node(const char *path) {
    char np[CFS_MAX_NAME];
    norm_path(path, np, sizeof(np));
    for (int i = 0; i < node_count; i++) {
        if (nodes[i].used && kstrcmp(nodes[i].name, np) == 0) return &nodes[i];
    }
    return NULL;
}

static cfs_node_t *add_node(const char *path, uint8_t type, uint16_t perms, uint32_t size, const uint8_t *data, uint8_t *odata, int overlay) {
    if (node_count >= (int)(CFS_MAX_FILES*2)) return NULL;
    cfs_node_t *n = &nodes[node_count++];
    kmemset(n, 0, sizeof(*n));
    norm_path(path, n->name, sizeof(n->name));
    n->type = type; n->perms = perms; n->size = size;
    n->data = data; n->overlay_data = odata; n->overlay = overlay; n->used = 1;
    return n;
}

int cfs_mount(const uint8_t *image, size_t size, const char *mp) {
    if (!image || size < sizeof(cfs_super_t)) return -1;
    const cfs_super_t *sb = (const cfs_super_t*)image;
    if (sb->magic != CFS_MAGIC) return -2;
    if (sb->version != CFS_VERSION) return -3;
    if (sb->total_size > size) return -4;
    if ((uint64_t)sb->table_offset +
        (uint64_t)sb->file_count * sizeof(cfs_disk_entry_t) > size) return -5;

    g_image = image; g_image_size = size;
    if (mp) kstrncpy(mountpoint, mp, sizeof(mountpoint));
    node_count = 0;
    kmemset(nodes, 0, sizeof(nodes));

    /* add mountpoint root */
    add_node("/ram", CFS_T_DIR, (uint16_t)0755, 0, NULL, NULL, 0);

    const cfs_disk_entry_t *tbl = (const cfs_disk_entry_t*)(image + sb->table_offset);
    for (uint32_t i = 0; i < sb->file_count && i < CFS_MAX_FILES; i++) {
        const cfs_disk_entry_t *e = &tbl[i];
        char full[CFS_MAX_NAME];
        /* names in image are like /init, /etc/... ; map under /ram */
        if (e->name[0] == '/') {
            kstrncpy(full, "/ram", sizeof(full));
            size_t m = 4; size_t j=0;
            while (e->name[j] && m+1 < sizeof(full)) full[m++] = e->name[j++];
            full[m]=0;
        } else {
            norm_path(e->name, full, sizeof(full));
        }
        /* ensure parent dirs exist */
        /* create implicit parent dirs */
        char tmp[CFS_MAX_NAME]; kstrncpy(tmp, full, sizeof(tmp));
        for (int k = (int)kstrlen(tmp)-1; k > 4; k--) {
            if (tmp[k] == '/') {
                tmp[k] = 0;
                if (!find_node(tmp)) add_node(tmp, CFS_T_DIR, (uint16_t)0755, 0, NULL, NULL, 0);
            }
        }
        const uint8_t *data = image + e->offset;
        add_node(full, e->type, e->perms, e->size, data, NULL, 0);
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
int cfs_is_dir(const char *path) { cfs_node_t *n=find_node(path); return n && n->type==CFS_T_DIR; }
uint32_t cfs_file_size(const char *path) { cfs_node_t *n=find_node(path); return n ? n->size : 0; }

int cfs_create_file(const char *path) {
    if (find_node(path)) return 0;
    /* ensure parent exists */
    char np[CFS_MAX_NAME]; norm_path(path, np, sizeof(np));
    char parent[CFS_MAX_NAME]; kstrncpy(parent, np, sizeof(parent));
    int slash = -1; for (int i=(int)kstrlen(parent)-1;i>=0;i--){ if(parent[i]=='/'){slash=i;break;} }
    if (slash > 0) { parent[slash]=0; if (!find_node(parent)) return -2; }
    cfs_node_t *n = add_node(np, CFS_T_FILE, (uint16_t)0644, 0, NULL, NULL, 1);
    return n ? 0 : -1;
}

int cfs_mkdir(const char *path) {
    if (find_node(path)) return 0;
    /* Parent must exist (same rule as file creation). */
    char np[CFS_MAX_NAME]; norm_path(path, np, sizeof(np));
    char parent[CFS_MAX_NAME]; kstrncpy(parent, np, sizeof(parent));
    int slash = -1; for (int i=(int)kstrlen(parent)-1;i>=0;i--){ if(parent[i]=='/'){slash=i;break;} }
    if (slash > 0) { parent[slash]=0; cfs_node_t *pn = find_node(parent); if (!pn || pn->type != CFS_T_DIR) return -2; }
    cfs_node_t *n = add_node(np, CFS_T_DIR, (uint16_t)0755, 0, NULL, NULL, 1);
    return n ? 0 : -1;
}

int cfs_write_file(const char *path, const void *buf, size_t size) {
    cfs_node_t *n = find_node(path);
    if (!n) { if (cfs_create_file(path) != 0) return -1; n = find_node(path); }
    if (!n || n->type != CFS_T_FILE) return -1;
    uint8_t *data = (uint8_t*)kmalloc(size + 1);
    if (!data) return -2;
    kmemcpy(data, buf, size);
    data[size] = 0;
    if (n->overlay && n->overlay_data) kfree(n->overlay_data);
    n->overlay_data = data;
    n->data = NULL;
    n->size = (uint32_t)size;
    n->overlay = 1;
    return (int)size;
}

int cfs_unlink(const char *path) {
    cfs_node_t *n = find_node(path);
    if (!n) return -1;
    if (n->type == CFS_T_DIR) {
        /* only remove if empty */
        char prefix[CFS_MAX_NAME]; kstrncpy(prefix, n->name, sizeof(prefix));
        size_t pl = kstrlen(prefix);
        for (int i=0;i<node_count;i++) {
            if (!nodes[i].used || &nodes[i]==n) continue;
            if (kstrncmp(nodes[i].name, prefix, pl)==0 && nodes[i].name[pl]=='/') return -2;
        }
    }
    if (n->overlay && n->overlay_data) kfree(n->overlay_data);
    n->used = 0;
    return 0;
}

int cfs_rename(const char *old_path, const char *new_path) {
    cfs_node_t *n = find_node(old_path);
    if (!n) return -1;
    char np[CFS_MAX_NAME];
    norm_path(new_path, np, sizeof(np));
    if (kstrlen(np) >= CFS_MAX_NAME - 1) return -4;
    if (find_node(np)) return -2; /* destination already exists */

    /* Parent of the destination must exist and be a directory. */
    char parent[CFS_MAX_NAME];
    kstrncpy(parent, np, sizeof(parent));
    int slash = -1;
    for (int i = (int)kstrlen(parent) - 1; i >= 0; i--)
        if (parent[i] == '/') { slash = i; break; }
    if (slash > 0) {
        parent[slash] = 0;
        cfs_node_t *pn = find_node(parent);
        if (!pn || pn->type != CFS_T_DIR) return -3;
    }

    char old[CFS_MAX_NAME];
    kstrncpy(old, n->name, sizeof(old));
    size_t oldl = kstrlen(old);
    /* Refuse to move a directory inside itself. */
    if (kstrncmp(np, old, oldl) == 0 && np[oldl] == '/') return -5;

    /* Rewrite the node and, for directories, every descendant path. */
    for (int i = 0; i < node_count; i++) {
        if (!nodes[i].used) continue;
        if (kstrncmp(nodes[i].name, old, oldl) != 0) continue;
        if (nodes[i].name[oldl] != 0 && nodes[i].name[oldl] != '/') continue;
        const char *rest = nodes[i].name + oldl;
        char full[CFS_MAX_NAME];
        size_t a = kstrlen(np), b = kstrlen(rest);
        if (a + b >= sizeof(full)) return -4;
        kmemcpy(full, np, a);
        kmemcpy(full + a, rest, b + 1);
        kstrncpy(nodes[i].name, full, sizeof(nodes[i].name));
    }
    return 0;
}

static int path_parent_match(const char *child, const char *dir) {
    /* child must be dir/<single-component> */
    char d[CFS_MAX_NAME]; norm_path(dir, d, sizeof(d));
    char c[CFS_MAX_NAME]; norm_path(child, c, sizeof(c));
    size_t dl = kstrlen(d);
    if (kstrncmp(c, d, dl) != 0) return 0;
    if (c[dl] != '/') return 0;
    const char *rest = c + dl + 1;
    if (!*rest) return 0;
    for (const char *p = rest; *p; p++) if (*p == '/') return 0;
    return 1;
}

int cfs_list_dir(const char *path, cfs_list_cb cb, void *ctx) {
    if (!cb) return -1;
    char d[CFS_MAX_NAME]; norm_path(path, d, sizeof(d));
    cfs_node_t *dir = find_node(d);
    if (!dir || dir->type != CFS_T_DIR) return -1;
    int count = 0;
    for (int i = 0; i < node_count; i++) {
        if (!nodes[i].used) continue;
        if (path_parent_match(nodes[i].name, d)) {
            /* basename */
            const char *base = nodes[i].name;
            for (const char *p = nodes[i].name; *p; p++) if (*p == '/') base = p+1;
            cb(base, nodes[i].type == CFS_T_DIR, nodes[i].size, ctx);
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
    uint64_t table_end = (uint64_t)sb->table_offset +
                         (uint64_t)sb->file_count * sizeof(cfs_disk_entry_t);
    if (table_end > g_image_size) return -5;
    const cfs_disk_entry_t *tbl = (const cfs_disk_entry_t*)(g_image + sb->table_offset);
    for (uint32_t i = 0; i < sb->file_count; i++) {
        const cfs_disk_entry_t *e = &tbl[i];
        if ((uint64_t)e->offset + e->size > sb->total_size) return -3;
        uint32_t sum = fnv1a(g_image + e->offset, e->size);
        if (sum != e->checksum) return -4;
    }
    return 0;
}
