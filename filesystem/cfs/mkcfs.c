/*
 * mkcfs - build an InsaneOS CFS image
 * Usage: mkcfs <output> <rootdir>
 * Packs files from rootdir into a CFS1 image. Paths stored as /path/from/root.
 */
#include <stdio.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <dirent.h>
#include <sys/stat.h>

#define CFS_MAGIC 0x31465343u
#define CFS_VERSION 1
#define CFS_MAX_NAME 56
#define CFS_MAX_FILES 128
#define CFS_T_FILE 1
#define CFS_T_DIR  2

typedef struct {
    uint32_t magic;
    uint32_t version;
    uint32_t total_size;
    uint32_t file_count;
    uint32_t table_offset;
    uint32_t data_offset;
    uint32_t reserved[2];
} __attribute__((packed)) cfs_super_t;

typedef struct {
    char name[CFS_MAX_NAME];
    uint32_t offset;
    uint32_t size;
    uint8_t  type;
    uint8_t  perms;
    uint16_t reserved;
    uint32_t checksum;
} __attribute__((packed)) cfs_disk_entry_t;

typedef struct {
    char src[1024];
    char name[CFS_MAX_NAME];
    uint8_t type;
    uint8_t perms;
    uint32_t size;
    uint8_t *data;
} item_t;

static item_t items[CFS_MAX_FILES];
static int item_count = 0;

static uint32_t fnv1a(const uint8_t *data, size_t len) {
    uint32_t h = 2166136261u;
    for (size_t i=0;i<len;i++){ h ^= data[i]; h *= 16777619u; }
    return h;
}

static void add_item(const char *src, const char *name, uint8_t type, uint8_t perms) {
    if (item_count >= CFS_MAX_FILES) { fprintf(stderr,"mkcfs: too many files\n"); exit(1); }
    item_t *it = &items[item_count++];
    memset(it,0,sizeof(*it));
    strncpy(it->src, src, sizeof(it->src)-1);
    strncpy(it->name, name, sizeof(it->name)-1);
    it->type = type;
    it->perms = perms;
    it->size = 0;
    it->data = NULL;
    if (type == CFS_T_FILE) {
        FILE *f = fopen(src, "rb");
        if (!f) { fprintf(stderr,"mkcfs: cannot open %s\n", src); exit(1); }
        fseek(f,0,SEEK_END);
        long sz = ftell(f);
        fseek(f,0,SEEK_SET);
        it->size = (uint32_t)sz;
        it->data = (uint8_t*)malloc(sz ? sz : 1);
        if (sz) fread(it->data,1,sz,f);
        fclose(f);
    }
}

static int cmp_items(const void *a, const void *b) {
    const item_t *ia=a,*ib=b;
    return strcmp(ia->name, ib->name);
}

static void walk(const char *root, const char *rel) {
    char path[1024];
    if (rel[0]) snprintf(path,sizeof(path),"%s/%s", root, rel);
    else snprintf(path,sizeof(path),"%s", root);

    DIR *d = opendir(path);
    if (!d) { fprintf(stderr,"mkcfs: cannot opendir %s\n", path); exit(1); }
    struct dirent *de;
    while ((de = readdir(d))) {
        if (strcmp(de->d_name,".")==0 || strcmp(de->d_name,"..")==0) continue;
        char child_rel[512];
        char child_src[1024];
        if (rel[0]) snprintf(child_rel,sizeof(child_rel),"%s/%s", rel, de->d_name);
        else snprintf(child_rel,sizeof(child_rel),"%s", de->d_name);
        snprintf(child_src,sizeof(child_src),"%s/%s", root, child_rel);

        struct stat st;
        if (stat(child_src,&st)!=0) { fprintf(stderr,"mkcfs: stat failed %s\n",child_src); exit(1); }
        char name[CFS_MAX_NAME];
        int name_len = snprintf(name, sizeof(name), "/%s", child_rel);
        if (name_len < 0 || name_len >= (int)sizeof(name)) {
            fprintf(stderr, "mkcfs: path too long: /%s\n", child_rel);
            exit(1);
        }

        if (S_ISDIR(st.st_mode)) {
            add_item(child_src, name, CFS_T_DIR, (uint8_t)0755);
            walk(root, child_rel);
        } else if (S_ISREG(st.st_mode)) {
            uint8_t perms = (uint8_t)((st.st_mode & S_IXUSR) ? 0755 : 0644);
            add_item(child_src, name, CFS_T_FILE, perms);
        }
    }
    closedir(d);
}

int main(int argc, char **argv) {
    if (argc != 3) {
        fprintf(stderr,"Usage: %s <output.cfs> <rootdir>\n", argv[0]);
        return 1;
    }
    const char *out = argv[1];
    const char *root = argv[2];

    walk(root, "");
    qsort(items, item_count, sizeof(item_t), cmp_items);

    cfs_super_t sb;
    memset(&sb,0,sizeof(sb));
    sb.magic = CFS_MAGIC;
    sb.version = CFS_VERSION;
    sb.file_count = (uint32_t)item_count;
    sb.table_offset = sizeof(cfs_super_t);
    sb.data_offset = (uint32_t)(sizeof(cfs_super_t) + sizeof(cfs_disk_entry_t) * CFS_MAX_FILES);

    uint32_t data_size = 0;
    for (int i=0;i<item_count;i++) data_size += items[i].size;
    sb.total_size = sb.data_offset + data_size;

    uint8_t *img = (uint8_t*)calloc(1, sb.total_size);
    if (!img) { fprintf(stderr,"mkcfs: oom\n"); return 1; }
    memcpy(img, &sb, sizeof(sb));

    cfs_disk_entry_t *table = (cfs_disk_entry_t*)(img + sb.table_offset);
    uint32_t cursor = sb.data_offset;
    for (int i=0;i<item_count;i++) {
        cfs_disk_entry_t *e = &table[i];
        memset(e,0,sizeof(*e));
        strncpy(e->name, items[i].name, CFS_MAX_NAME-1);
        e->offset = cursor;
        e->size = items[i].size;
        e->type = items[i].type;
        e->perms = items[i].perms;
        e->checksum = fnv1a(items[i].data, items[i].size);
        if (items[i].size) memcpy(img + cursor, items[i].data, items[i].size);
        cursor += items[i].size;
    }

    FILE *f = fopen(out,"wb");
    if (!f) { fprintf(stderr,"mkcfs: cannot write %s\n", out); return 1; }
    fwrite(img,1,sb.total_size,f);
    fclose(f);
    free(img);
    printf("mkcfs: wrote %s (%u bytes, %d entries)\n", out, sb.total_size, item_count);
    return 0;
}
