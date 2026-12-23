#include "fs.h"
#include "string.h"
#include "rtc.h"
#include "ata.h"
#include "part.h"
#include "serial.h"
#include "mm.h"

static fs_file_t files[FS_MAX_FILES];
static fs_dir_t  dirs[FS_MAX_DIRS];

/* MuFS block-backed persistence (defined at the bottom of this file). */
static void persist_meta(void);
static bool_t persist_inode(int i);
static bool_t persist_data(int fd, uint32_t offset, uint32_t len);
static bool_t persist_bitmap(void);
static void blocks_trim(fs_file_t* f, uint32_t keep_bytes);
static void blocks_release(fs_file_t* f);

static bool_t has_slash(const char* s) {
    for (; *s; s++) if (*s == '/') return true;
    return false;
}

static bool_t file_exists(const char* path) {
    if (!*path) return false;
    for (int i = 0; i < FS_MAX_FILES; i++) {
        if (files[i].used && !files[i].deleted &&
            strcmp(files[i].name, path) == 0) return true;
    }
    return false;
}

static bool_t dir_exists(const char* path) {
    if (!*path) return true;                  /* root */
    for (int i = 0; i < FS_MAX_DIRS; i++) {
        if (dirs[i].used && strcmp(dirs[i].name, path) == 0) return true;
    }
    return false;
}

/* Split "a/b/c" into parent "a/b" and base "c". Root has an empty parent. */
static bool_t split_parent(const char* path, char* parent, const char** base) {
    if (!path || !*path || path[0] == '/' || strlen(path) >= FS_MAX_NAME)
        return false;
    const char* slash = NULL;
    for (const char* p = path; *p; p++) {
        if (*p == '/') {
            if (p == path || p[1] == '\0' || p[1] == '/') return false;
            slash = p;
        }
    }
    if (!slash) {
        parent[0] = '\0';
        *base = path;
        return true;
    }
    uint32_t n = (uint32_t)(slash - path);
    memcpy(parent, path, n);
    parent[n] = '\0';
    *base = slash + 1;
    return true;
}

/* ---- page-backed file buffers ---------------------------------------- */

static void file_release_buf(fs_file_t* f) {
    if (f->data && f->capacity) {
        mm_free_pages(f->data, f->capacity / PAGE_SIZE);
    }
    f->data = NULL;
    f->capacity = 0;
}

/* Grow the buffer to at least `need` bytes (page multiples, doubling up to
 * FS_MAX_SIZE). Returns false when contiguous frames run out. */
static bool_t file_reserve(fs_file_t* f, uint32_t need) {
    if (need <= f->capacity) return true;
    if (need > FS_MAX_SIZE) return false;

    uint32_t cap = f->capacity ? f->capacity : PAGE_SIZE;
    while (cap < need && cap < FS_MAX_SIZE) {
        cap <<= 1;
        if (cap > FS_MAX_SIZE) cap = FS_MAX_SIZE;
    }
    if (cap < need) return false;

    void* p = mm_alloc_pages(cap / PAGE_SIZE);
    if (!p) return false;
    memset(p, 0, cap);
    if (f->data) {
        uint32_t keep = f->size < f->capacity ? f->size : f->capacity;
        memcpy(p, f->data, keep);
        mm_free_pages(f->data, f->capacity / PAGE_SIZE);
    }
    f->data = (char*)p;
    f->capacity = cap;
    return true;
}

void fs_init(void) {
    for (int i = 0; i < FS_MAX_FILES; i++) {
        file_release_buf(&files[i]);
        memset(&files[i], 0, sizeof(files[i]));
    }
    for (int i = 0; i < FS_MAX_DIRS; i++) {
        dirs[i].used = 0;
        dirs[i].name[0] = '\0';
    }
}

bool_t fs_is_file(const char* path) {
    return file_exists(path);
}

bool_t fs_is_dir(const char* path) {
    return dir_exists(path);
}

bool_t fs_parent_is_dir(const char* path) {
    char parent[FS_MAX_NAME];
    const char* base = NULL;
    if (!split_parent(path, parent, &base)) return false;
    return dir_exists(parent);
}

int fs_create(const char* path) {
    char parent[FS_MAX_NAME];
    const char* base = NULL;
    if (!split_parent(path, parent, &base)) return -1;
    if (!dir_exists(parent)) return -1;              /* parent not a directory */
    if (file_exists(path) || dir_exists(path)) return -1;

    for (int i = 0; i < FS_MAX_FILES; i++) {
        if (!files[i].used) {
            memset(&files[i], 0, sizeof(files[i]));
            strncpy(files[i].name, path, FS_MAX_NAME - 1);
            files[i].name[FS_MAX_NAME - 1] = '\0';
            files[i].used = 1;
            files[i].atime = files[i].mtime = files[i].ctime = rtc_now();
            files[i].uid = 0;
            files[i].gid = 0;
            files[i].mode = 0644;
            persist_meta();
            persist_inode(i);
            return i;
        }
    }
    return -1;  /* No free slots */
}

int fs_mkdir(const char* path) {
    char parent[FS_MAX_NAME];
    const char* base = NULL;
    if (!split_parent(path, parent, &base)) return -1;
    if (!dir_exists(parent)) return -1;
    if (file_exists(path) || dir_exists(path)) return -1;

    for (int i = 0; i < FS_MAX_DIRS; i++) {
        if (!dirs[i].used) {
            strncpy(dirs[i].name, path, FS_MAX_NAME - 1);
            dirs[i].name[FS_MAX_NAME - 1] = '\0';
            dirs[i].used = 1;
            dirs[i].uid = 0;
            dirs[i].gid = 0;
            dirs[i].mode = 0755;
            persist_meta();
            return 0;
        }
    }
    return -1;
}

bool_t fs_dir_is_empty(const char* path) {
    if (!dir_exists(path)) return false;
    uint32_t n = strlen(path);
    for (int i = 0; i < FS_MAX_FILES; i++) {
        if (!files[i].used || files[i].deleted) continue;
        if (strncmp(files[i].name, path, n) == 0 && files[i].name[n] == '/')
            return false;
    }
    for (int i = 0; i < FS_MAX_DIRS; i++) {
        if (!dirs[i].used) continue;
        if (strncmp(dirs[i].name, path, n) == 0 && dirs[i].name[n] == '/')
            return false;
    }
    return true;
}

int fs_rmdir(const char* path) {
    if (!*path || !dir_exists(path) || !fs_dir_is_empty(path)) return -1;
    for (int i = 0; i < FS_MAX_DIRS; i++) {
        if (dirs[i].used && strcmp(dirs[i].name, path) == 0) {
            dirs[i].used = 0;
            dirs[i].name[0] = '\0';
            persist_meta();
            return 0;
        }
    }
    return -1;
}

/* Enumerate a directory: subdirectories first, then files. */
static bool_t child_name(const char* dir, const char* path, const char** out) {
    if (!*dir) {
        if (has_slash(path)) return false;
        *out = path;
        return true;
    }
    uint32_t n = strlen(dir);
    if (strncmp(path, dir, n) != 0 || path[n] != '/') return false;
    const char* rest = path + n + 1;
    if (!*rest || has_slash(rest)) return false;
    *out = rest;
    return true;
}

int fs_dir_count(const char* path) {
    if (!dir_exists(path)) return -1;
    int n = 0;
    const char* name;
    for (int i = 0; i < FS_MAX_DIRS; i++) {
        if (dirs[i].used && child_name(path, dirs[i].name, &name)) n++;
    }
    for (int i = 0; i < FS_MAX_FILES; i++) {
        if (files[i].used && !files[i].deleted &&
            child_name(path, files[i].name, &name)) n++;
    }
    return n;
}

bool_t fs_dir_get(const char* path, int idx, fs_dirent_t* out) {
    if (!dir_exists(path) || idx < 0 || !out) return false;
    const char* name;
    for (int i = 0; i < FS_MAX_DIRS; i++) {
        if (!dirs[i].used) continue;
        if (!child_name(path, dirs[i].name, &name)) continue;
        if (idx-- == 0) {
            strncpy(out->name, name, FS_MAX_NAME - 1);
            out->name[FS_MAX_NAME - 1] = '\0';
            out->is_dir = true;
            out->size = 0;
            out->slot = -1;
            return true;
        }
    }
    for (int i = 0; i < FS_MAX_FILES; i++) {
        if (!files[i].used || files[i].deleted) continue;
        if (!child_name(path, files[i].name, &name)) continue;
        if (idx-- == 0) {
            strncpy(out->name, name, FS_MAX_NAME - 1);
            out->name[FS_MAX_NAME - 1] = '\0';
            out->is_dir = false;
            out->size = files[i].size;
            out->slot = i;
            return true;
        }
    }
    return false;
}

int fs_write(int fd, const char* data, uint32_t len) {
    if (fd < 0 || fd >= FS_MAX_FILES || !files[fd].used) return -1;
    if (len > FS_MAX_SIZE) len = FS_MAX_SIZE;
    if (!file_reserve(&files[fd], len)) return -1;
    if (len) memcpy(files[fd].data, data, len);
    uint32_t old = files[fd].size;
    files[fd].size = len;
    if (len < old) {
        blocks_trim(&files[fd], len);
        persist_bitmap();
    }
    files[fd].mtime = files[fd].ctime = rtc_now();
    bool_t written = len ? persist_data(fd, 0, len) : persist_inode(fd);
    if (!written) return -1;
    return (int)len;
}

int fs_read(int fd, char* buf, uint32_t maxlen) {
    if (fd < 0 || fd >= FS_MAX_FILES || !files[fd].used) return -1;
    uint32_t n = files[fd].size;
    if (n > maxlen) n = maxlen;
    if (n && files[fd].data) memcpy(buf, files[fd].data, n);
    else n = 0;
    files[fd].atime = rtc_now();
    return (int)n;
}

/* Block release/trim are defined with the MuFS allocator below; only the
 * RAM buffer is dropped here. */
static void file_forget(fs_file_t* f) {
    blocks_release(f);
    file_release_buf(f);
}

int fs_delete(const char* name) {
    for (int i = 0; i < FS_MAX_FILES; i++) {
        if (files[i].used && !files[i].deleted && strcmp(files[i].name, name) == 0) {
            /* Keep the data alive while open fds still point at this slot. */
            files[i].name[0] = '\0';
            files[i].deleted = 1;
            files[i].ctime = rtc_now();
            if (files[i].refs == 0) {
                file_forget(&files[i]);
                files[i].used = 0;
                files[i].size = 0;
                files[i].deleted = 0;
                files[i].atime = files[i].mtime = files[i].ctime = 0;
            }
            persist_meta();
            return 0;
        }
    }
    return -1;
}

int fs_open(const char* name) {
    for (int i = 0; i < FS_MAX_FILES; i++) {
        if (files[i].used && !files[i].deleted &&
            strcmp(files[i].name, name) == 0) return i;
    }
    return -1;
}

int fs_ref(int slot) {
    if (slot < 0 || slot >= FS_MAX_FILES || !files[slot].used) return -1;
    files[slot].refs++;
    return 0;
}

int fs_unref(int slot) {
    if (slot < 0 || slot >= FS_MAX_FILES || !files[slot].used) return -1;
    if (files[slot].refs > 0) files[slot].refs--;
    if (files[slot].refs == 0 && files[slot].deleted) {
        file_forget(&files[slot]);
        files[slot].used = 0;
        files[slot].size = 0;
        files[slot].deleted = 0;
        files[slot].atime = files[slot].mtime = files[slot].ctime = 0;
        persist_meta();
    }
    return 0;
}

int fs_rename(int slot, const char* new_name) {
    if (slot < 0 || slot >= FS_MAX_FILES || !files[slot].used ||
        files[slot].deleted) return -1;
    char parent[FS_MAX_NAME];
    const char* base = NULL;
    if (!split_parent(new_name, parent, &base)) return -1;
    if (!dir_exists(parent) || dir_exists(new_name)) return -1;
    for (int i = 0; i < FS_MAX_FILES; i++) {
        if (i != slot && files[i].used && !files[i].deleted &&
            strcmp(files[i].name, new_name) == 0)
            return -1;
    }
    strncpy(files[slot].name, new_name, FS_MAX_NAME - 1);
    files[slot].name[FS_MAX_NAME - 1] = '\0';
    files[slot].ctime = rtc_now();
    persist_meta();
    return 0;
}

/* True when name is `prefix` itself or a path below it; *tail is the offset
 * of the '/' or the terminating NUL. */
static bool_t name_under(const char* name, const char* prefix, uint32_t plen,
                         uint32_t* tail) {
    if (strncmp(name, prefix, plen) != 0) return false;
    if (name[plen] != '/' && name[plen] != '\0') return false;
    *tail = plen;
    return true;
}

/* Rename a whole directory subtree. The target must not exist and must not
 * be inside the source; all new names are validated before any mutation. */
int fs_rename_dir(const char* old_path, const char* new_path) {
    if (!old_path || !*old_path || !new_path || !*new_path) return -1;
    if (!dir_exists(old_path)) return -1;
    uint32_t ol = strlen(old_path);
    uint32_t nl = strlen(new_path);
    if (ol >= FS_MAX_NAME || nl >= FS_MAX_NAME) return -1;

    char parent[FS_MAX_NAME];
    const char* base = NULL;
    if (!split_parent(new_path, parent, &base)) return -1;
    if (!dir_exists(parent)) return -1;
    if (file_exists(new_path) || dir_exists(new_path)) return -1;
    if (strncmp(new_path, old_path, ol) == 0 &&
        (new_path[ol] == '/' || new_path[ol] == '\0')) return -1;

    for (int i = 0; i < FS_MAX_DIRS; i++) {
        if (!dirs[i].used) continue;
        uint32_t tail = 0;
        if (!name_under(dirs[i].name, old_path, ol, &tail)) continue;
        if (nl + strlen(dirs[i].name + tail) >= FS_MAX_NAME) return -1;
    }
    for (int i = 0; i < FS_MAX_FILES; i++) {
        if (!files[i].used || files[i].deleted) continue;
        uint32_t tail = 0;
        if (!name_under(files[i].name, old_path, ol, &tail)) continue;
        if (nl + strlen(files[i].name + tail) >= FS_MAX_NAME) return -1;
    }

    for (int i = 0; i < FS_MAX_DIRS; i++) {
        if (!dirs[i].used) continue;
        uint32_t tail = 0;
        if (!name_under(dirs[i].name, old_path, ol, &tail)) continue;
        char tmp[FS_MAX_NAME];
        uint32_t rest = strlen(dirs[i].name + tail);
        memcpy(tmp, new_path, nl);
        memcpy(tmp + nl, dirs[i].name + tail, rest + 1);
        memcpy(dirs[i].name, tmp, nl + rest + 1);
    }
    for (int i = 0; i < FS_MAX_FILES; i++) {
        if (!files[i].used || files[i].deleted) continue;
        uint32_t tail = 0;
        if (!name_under(files[i].name, old_path, ol, &tail)) continue;
        char tmp[FS_MAX_NAME];
        uint32_t rest = strlen(files[i].name + tail);
        memcpy(tmp, new_path, nl);
        memcpy(tmp + nl, files[i].name + tail, rest + 1);
        memcpy(files[i].name, tmp, nl + rest + 1);
        files[i].ctime = rtc_now();
    }
    persist_meta();
    return 0;
}

int fs_count(void) {
    int n = 0;
    for (int i = 0; i < FS_MAX_FILES; i++)
        if (files[i].used && !files[i].deleted) n++;
    return n;
}

/* Slots actually occupied (including unlinked-but-open files). */
int fs_used_slots(void) {
    int n = 0;
    for (int i = 0; i < FS_MAX_FILES; i++)
        if (files[i].used) n++;
    return n;
}

const char* fs_name(int idx) {
    int count = 0;
    for (int i = 0; i < FS_MAX_FILES; i++) {
        if (files[i].used && !files[i].deleted) {
            if (count == idx) return files[i].name;
            count++;
        }
    }
    return NULL;
}

uint32_t fs_size(int idx) {
    int count = 0;
    for (int i = 0; i < FS_MAX_FILES; i++) {
        if (files[i].used && !files[i].deleted) {
            if (count == idx) return files[i].size;
            count++;
        }
    }
    return 0;
}

/* ---- fd-oriented API (fd is the slot index, as fs_open returns) ---- */

const char* fs_fd_data(int fd) {
    if (fd < 0 || fd >= FS_MAX_FILES || !files[fd].used) return NULL;
    return files[fd].data;
}

uint32_t fs_fd_size(int fd) {
    if (fd < 0 || fd >= FS_MAX_FILES || !files[fd].used) return 0;
    return files[fd].size;
}

int fs_fd_truncate(int fd) {
    return fs_truncate(fd, 0);
}

/* Resize a file to an exact length. Growing zero-fills the new tail;
 * shrinking only drops the size (stale bytes are never exposed because
 * every reader stops at size). */
int fs_truncate(int fd, uint32_t len) {
    if (fd < 0 || fd >= FS_MAX_FILES || !files[fd].used) return -1;
    if (len > FS_MAX_SIZE) return -1;

    uint32_t old = files[fd].size;
    if (len > old) {
        if (!file_reserve(&files[fd], len)) return -1;
        memset(files[fd].data + old, 0, len - old);
    }
    files[fd].size = len;
    if (len < old) {
        blocks_trim(&files[fd], len);
        persist_bitmap();
    }
    files[fd].mtime = files[fd].ctime = rtc_now();
    persist_inode(fd);
    if (len == 0) persist_meta();
    return 0;
}

uint32_t fs_fd_atime(int fd) {
    if (fd < 0 || fd >= FS_MAX_FILES || !files[fd].used) return 0;
    return files[fd].atime;
}

uint32_t fs_fd_mtime(int fd) {
    if (fd < 0 || fd >= FS_MAX_FILES || !files[fd].used) return 0;
    return files[fd].mtime;
}

uint32_t fs_fd_ctime(int fd) {
    if (fd < 0 || fd >= FS_MAX_FILES || !files[fd].used) return 0;
    return files[fd].ctime;
}

void fs_set_times(int fd, uint32_t atime, uint32_t mtime) {
    if (fd < 0 || fd >= FS_MAX_FILES || !files[fd].used) return;
    files[fd].atime = atime;
    files[fd].mtime = mtime;
    files[fd].ctime = rtc_now();
    persist_inode(fd);
}

int fs_read_at(int fd, uint32_t offset, char* buf, uint32_t len) {
    if (fd < 0 || fd >= FS_MAX_FILES || !files[fd].used) return -1;
    if (offset >= files[fd].size || !files[fd].data) return 0;
    uint32_t n = files[fd].size - offset;
    if (n > len) n = len;
    memcpy(buf, files[fd].data + offset, n);
    files[fd].atime = rtc_now();
    return (int)n;
}

int fs_write_at(int fd, uint32_t offset, const char* data, uint32_t len) {
    if (fd < 0 || fd >= FS_MAX_FILES || !files[fd].used) return -1;
    if (offset >= FS_MAX_SIZE) return -1;
    if (len > FS_MAX_SIZE - offset) len = FS_MAX_SIZE - offset;
    if (len && !file_reserve(&files[fd], offset + len)) return -1;
    if (len) memcpy(files[fd].data + offset, data, len);
    if (offset + len > files[fd].size) files[fd].size = offset + len;
    files[fd].mtime = files[fd].ctime = rtc_now();
    if (!persist_data(fd, offset, len)) return -1;
    return (int)len;
}

/* ---- ownership / permission metadata ---- */

static int file_slot_of(const char* path) {
    for (int i = 0; i < FS_MAX_FILES; i++) {
        if (files[i].used && !files[i].deleted &&
            strcmp(files[i].name, path) == 0) return i;
    }
    return -1;
}

static int dir_slot_of(const char* path) {
    if (!*path) return -2;                   /* root */
    for (int i = 0; i < FS_MAX_DIRS; i++) {
        if (dirs[i].used && strcmp(dirs[i].name, path) == 0) return i;
    }
    return -1;
}

bool_t fs_perm_slot(int slot, uint32_t* uid, uint32_t* gid, uint16_t* mode) {
    if (slot < 0 || slot >= FS_MAX_FILES || !files[slot].used) return false;
    if (uid)  *uid  = files[slot].uid;
    if (gid)  *gid  = files[slot].gid;
    if (mode) *mode = files[slot].mode;
    return true;
}

bool_t fs_perm_path(const char* path, uint32_t* uid, uint32_t* gid,
                    uint16_t* mode, bool_t* is_dir) {
    if (!path) return false;
    int fi = file_slot_of(path);
    if (fi >= 0) {
        if (uid)  *uid  = files[fi].uid;
        if (gid)  *gid  = files[fi].gid;
        if (mode) *mode = files[fi].mode;
        if (is_dir) *is_dir = false;
        return true;
    }
    int di = dir_slot_of(path);
    if (di != -1) {
        if (uid)  *uid  = (di == -2) ? 0 : dirs[di].uid;
        if (gid)  *gid  = (di == -2) ? 0 : dirs[di].gid;
        if (mode) *mode = (di == -2) ? 0755 : dirs[di].mode;
        if (is_dir) *is_dir = true;
        return true;
    }
    return false;
}

int fs_chmod_slot(int slot, uint16_t mode) {
    if (slot < 0 || slot >= FS_MAX_FILES || !files[slot].used) return -1;
    files[slot].mode = mode;
    files[slot].ctime = rtc_now();
    persist_inode(slot);
    return 0;
}

int fs_chmod_path(const char* path, uint16_t mode) {
    int fi = file_slot_of(path);
    if (fi >= 0) return fs_chmod_slot(fi, mode);
    int di = dir_slot_of(path);
    if (di < 0) return -1;
    dirs[di].mode = mode;
    persist_meta();
    return 0;
}

int fs_chown_slot(int slot, uint32_t uid, uint32_t gid) {
    if (slot < 0 || slot >= FS_MAX_FILES || !files[slot].used) return -1;
    files[slot].uid = uid;
    files[slot].gid = gid;
    files[slot].ctime = rtc_now();
    persist_inode(slot);
    return 0;
}

int fs_chown_path(const char* path, uint32_t uid, uint32_t gid) {
    int fi = file_slot_of(path);
    if (fi >= 0) return fs_chown_slot(fi, uid, gid);
    int di = dir_slot_of(path);
    if (di < 0) return -1;
    dirs[di].uid = uid;
    dirs[di].gid = gid;
    persist_meta();
    return 0;
}

/* ===================== MuFS v3: block-backed ATA storage ==============
 * 4KB blocks, 4MB region (blocks 0..1023):
 *   0      superblock
 *   1      block bitmap (1 = used)
 *   2..4   inode table (64 x 144 bytes)
 *   5      directory table (32 x 80 bytes)
 *   6      journal header
 *   7      journal bitmap copy
 *   8..10  journal inode copy
 *   11     journal directory copy
 *   12..   data blocks
 * Each inode has 8 direct blocks plus one single-indirect block, so a
 * 3MB file fits; metadata commits are journaled, data writes are direct.
 * Swap starts after LBA 8192 (see swap.c), never overlapping this area. */

#define MUFS_MAGIC          "MUFS"
#define MUFS_VERSION        3u
#define MUFS_BLOCK_SIZE     4096u
#define MUFS_TOTAL_BLOCKS   1024u
#define MUFS_PTRS           (MUFS_BLOCK_SIZE / 4u)
#define MUFS_INODE_SIZE     144u
#define MUFS_DIRENT_SIZE    80u

static uint32_t super_offset;   /* 512 on the bootable IDE appliance */
#define MUFS_BITMAP_BLOCK   1u
#define MUFS_INODE_BLOCK    2u
#define MUFS_INODE_BLOCKS   3u
#define MUFS_DIR_BLOCK      5u
#define MUFS_JH_BLOCK       6u
#define MUFS_JB_BLOCK       7u
#define MUFS_JI_BLOCK       8u
#define MUFS_JD_BLOCK       11u
#define MUFS_DATA_BLOCK     12u

#define MUFS_J_MAGIC        0x4D554C33u   /* 'MUL3' */

typedef struct {
    char     magic[4];
    uint32_t version;
    uint32_t block_size;
    uint32_t total_blocks;
    uint32_t data_start;
    uint32_t inode_count;
    uint32_t dir_count;
    uint32_t generation;
    uint32_t reserved[8];
} __attribute__((packed)) mufs_sb_t;

typedef struct {
    char     name[FS_MAX_NAME];
    uint32_t size;
    uint32_t flags;                 /* bit0 used, bit1 deleted */
    uint32_t blocks[FS_DIRECT_BLOCKS];
    uint32_t indirect;
    uint32_t atime;
    uint32_t mtime;
    uint32_t ctime;
    uint32_t uid;
    uint32_t gid;
    uint16_t mode;
    uint16_t pad;
    uint32_t reserved[3];
} __attribute__((packed)) mufs_inode_t;

typedef struct {
    char     name[FS_MAX_NAME];
    uint32_t used;
    uint32_t uid;
    uint32_t gid;
    uint16_t mode;
    uint16_t pad;
} __attribute__((packed)) mufs_dir_t;

static bool_t   persist_active = false;
static uint32_t persist_gen = 0;
static uint32_t disk_blocks = 0;

static uint8_t  block_map[MUFS_BLOCK_SIZE];                 /* 1 = used */
static uint8_t  inode_table[MUFS_INODE_BLOCKS * MUFS_BLOCK_SIZE];
static uint8_t  dir_table[MUFS_BLOCK_SIZE];
static uint32_t iblk_tmp[MUFS_PTRS];

static bool_t blk_used(uint32_t b) {
    return b < MUFS_TOTAL_BLOCKS &&
           (block_map[b >> 3] & (uint8_t)(1u << (b & 7))) != 0;
}

static void blk_mark(uint32_t b, bool_t used) {
    if (b >= MUFS_TOTAL_BLOCKS) return;
    if (used) block_map[b >> 3] |= (uint8_t)(1u << (b & 7));
    else      block_map[b >> 3] &= (uint8_t)~(1u << (b & 7));
}

static uint32_t blk_alloc(void) {
    for (uint32_t b = MUFS_DATA_BLOCK; b < disk_blocks; b++) {
        if (!blk_used(b)) { blk_mark(b, true); return b; }
    }
    return 0;
}

static bool_t blk_write(uint32_t b, const void* src, uint32_t len) {
    if (b >= disk_blocks || len > (disk_blocks - b) * MUFS_BLOCK_SIZE) return false;
    return ata_write_bytes(b * MUFS_BLOCK_SIZE, src, len) == (int)len;
}

static void blk_read(uint32_t b, void* dst, uint32_t len) {
    ata_read_bytes(b * MUFS_BLOCK_SIZE, dst, len);
}

/* Logical block -> physical block (0 = hole). */
static uint32_t file_block_get(const fs_file_t* f, uint32_t lb) {
    if (lb < FS_DIRECT_BLOCKS) return f->blocks[lb];
    lb -= FS_DIRECT_BLOCKS;
    if (!f->indirect || lb >= MUFS_PTRS) return 0;
    blk_read(f->indirect, iblk_tmp, MUFS_BLOCK_SIZE);
    return iblk_tmp[lb];
}

/* Logical block -> physical block, allocating on demand. */
static uint32_t file_block_alloc(fs_file_t* f, uint32_t lb) {
    if (lb < FS_DIRECT_BLOCKS) {
        if (!f->blocks[lb]) f->blocks[lb] = blk_alloc();
        return f->blocks[lb];
    }
    lb -= FS_DIRECT_BLOCKS;
    if (lb >= MUFS_PTRS) return 0;
    if (!f->indirect) {
        uint32_t b = blk_alloc();
        if (!b) return 0;
        memset(iblk_tmp, 0, MUFS_BLOCK_SIZE);
        blk_write(b, iblk_tmp, MUFS_BLOCK_SIZE);
        f->indirect = b;
    }
    blk_read(f->indirect, iblk_tmp, MUFS_BLOCK_SIZE);
    if (!iblk_tmp[lb]) {
        uint32_t b = blk_alloc();
        if (!b) return 0;
        iblk_tmp[lb] = b;
        blk_write(f->indirect, iblk_tmp, MUFS_BLOCK_SIZE);
    }
    return iblk_tmp[lb];
}

static bool_t persist_bitmap(void) {
    return !persist_active || blk_write(MUFS_BITMAP_BLOCK, block_map, MUFS_BLOCK_SIZE);
}

/* Free the on-disk blocks that back a file beyond `keep_bytes`, including
 * the indirect block when it is no longer needed. */
static void blocks_trim(fs_file_t* f, uint32_t keep_bytes) {
    uint32_t keep = (keep_bytes + MUFS_BLOCK_SIZE - 1) / MUFS_BLOCK_SIZE;
    for (uint32_t i = keep; i < FS_DIRECT_BLOCKS; i++) {
        if (f->blocks[i]) {
            if (persist_active) blk_mark(f->blocks[i], false);
            f->blocks[i] = 0;
        }
    }
    if (!f->indirect) return;
    if (keep <= FS_DIRECT_BLOCKS) {
        if (persist_active) {
            blk_read(f->indirect, iblk_tmp, MUFS_BLOCK_SIZE);
            for (uint32_t j = 0; j < MUFS_PTRS; j++)
                if (iblk_tmp[j]) blk_mark(iblk_tmp[j], false);
            blk_mark(f->indirect, false);
        }
        f->indirect = 0;
        return;
    }
    if (!persist_active) return;
    blk_read(f->indirect, iblk_tmp, MUFS_BLOCK_SIZE);
    uint32_t first = keep - FS_DIRECT_BLOCKS;
    bool_t changed = false;
    for (uint32_t j = first; j < MUFS_PTRS; j++) {
        if (iblk_tmp[j]) {
            blk_mark(iblk_tmp[j], false);
            iblk_tmp[j] = 0;
            changed = true;
        }
    }
    if (changed) blk_write(f->indirect, iblk_tmp, MUFS_BLOCK_SIZE);
}

static void blocks_release(fs_file_t* f) {
    blocks_trim(f, 0);
    persist_bitmap();
}

static bool_t persist_inode(int i) {
    if (!persist_active) return true;
    if (i < 0 || i >= FS_MAX_FILES) return false;
    mufs_inode_t ino;
    memset(&ino, 0, sizeof(ino));
    memcpy(ino.name, files[i].name, FS_MAX_NAME);
    ino.size = files[i].size;
    ino.flags = (files[i].used ? 1u : 0u) | (files[i].deleted ? 2u : 0u);
    for (int b = 0; b < FS_DIRECT_BLOCKS; b++) ino.blocks[b] = files[i].blocks[b];
    ino.indirect = files[i].indirect;
    ino.atime = files[i].atime;
    ino.mtime = files[i].mtime;
    ino.ctime = files[i].ctime;
    ino.uid = files[i].uid;
    ino.gid = files[i].gid;
    ino.mode = files[i].mode;
    return ata_write_bytes(MUFS_INODE_BLOCK * MUFS_BLOCK_SIZE +
                    (uint32_t)i * MUFS_INODE_SIZE, &ino, sizeof(ino)) == (int)sizeof(ino);
}

/* Write the blocks touched by one file range, allocating as needed. */
static bool_t persist_data(int fd, uint32_t offset, uint32_t len) {
    if (!persist_active || !len) return true;
    if (fd < 0 || fd >= FS_MAX_FILES) return false;
    fs_file_t* f = &files[fd];
    if (!f->data) return false;
    uint32_t first = offset / MUFS_BLOCK_SIZE;
    uint32_t last  = (offset + len - 1) / MUFS_BLOCK_SIZE;
    for (uint32_t lb = first; lb <= last; lb++) {
        uint32_t blk = file_block_alloc(f, lb);
        if (!blk) return false;
        uint32_t start = lb * MUFS_BLOCK_SIZE;
        uint32_t in_blk = (offset > start) ? (offset - start) : 0;
        uint32_t n = MUFS_BLOCK_SIZE - in_blk;
        uint32_t avail = (offset + len > start + in_blk)
                         ? (offset + len - (start + in_blk)) : 0;
        if (n > avail) n = avail;
        if (n && !blk_write(blk, f->data + start + in_blk, n)) return false;
    }
    return persist_bitmap() && persist_inode(fd);
}

/* Full metadata commit: journal copies, header, real tables, header clear. */
static void persist_meta(void) {
    if (!persist_active) return;

    memset(inode_table, 0, sizeof(inode_table));
    memset(dir_table, 0, sizeof(dir_table));
    for (int i = 0; i < FS_MAX_FILES; i++) {
        if (!files[i].used) continue;
        mufs_inode_t* ino = (mufs_inode_t*)(inode_table + (uint32_t)i * MUFS_INODE_SIZE);
        memcpy(ino->name, files[i].name, FS_MAX_NAME);
        ino->size = files[i].size;
        ino->flags = (files[i].used ? 1u : 0u) | (files[i].deleted ? 2u : 0u);
        for (int b = 0; b < FS_DIRECT_BLOCKS; b++) ino->blocks[b] = files[i].blocks[b];
        ino->indirect = files[i].indirect;
        ino->atime = files[i].atime;
        ino->mtime = files[i].mtime;
        ino->ctime = files[i].ctime;
        ino->uid = files[i].uid;
        ino->gid = files[i].gid;
        ino->mode = files[i].mode;
    }
    for (int i = 0; i < FS_MAX_DIRS; i++) {
        mufs_dir_t* d = (mufs_dir_t*)(dir_table + (uint32_t)i * MUFS_DIRENT_SIZE);
        memcpy(d->name, dirs[i].name, FS_MAX_NAME);
        d->used = dirs[i].used;
        d->uid = dirs[i].uid;
        d->gid = dirs[i].gid;
        d->mode = dirs[i].mode;
    }

    uint32_t jh[8];
    memset(jh, 0, sizeof(jh));
    jh[0] = MUFS_J_MAGIC;
    jh[1] = persist_gen;
    blk_write(MUFS_JB_BLOCK, block_map, MUFS_BLOCK_SIZE);
    blk_write(MUFS_JI_BLOCK, inode_table, sizeof(inode_table));
    blk_write(MUFS_JD_BLOCK, dir_table, MUFS_BLOCK_SIZE);
    blk_write(MUFS_JH_BLOCK, jh, sizeof(jh));

    blk_write(MUFS_BITMAP_BLOCK, block_map, MUFS_BLOCK_SIZE);
    blk_write(MUFS_INODE_BLOCK, inode_table, sizeof(inode_table));
    blk_write(MUFS_DIR_BLOCK, dir_table, MUFS_BLOCK_SIZE);

    jh[0] = 0;
    blk_write(MUFS_JH_BLOCK, jh, sizeof(jh));
}

/* Write one file's whole body (fs_sync). */
static void persist_file(int fd) {
    if (!persist_active || fd < 0 || fd >= FS_MAX_FILES) return;
    fs_file_t* f = &files[fd];
    if (!f->used || !f->size || !f->data) return;
    uint32_t blocks = (f->size + MUFS_BLOCK_SIZE - 1) / MUFS_BLOCK_SIZE;
    for (uint32_t lb = 0; lb < blocks; lb++) {
        uint32_t blk = file_block_alloc(f, lb);
        if (!blk) break;
        uint32_t start = lb * MUFS_BLOCK_SIZE;
        uint32_t n = f->size - start;
        if (n > MUFS_BLOCK_SIZE) n = MUFS_BLOCK_SIZE;
        blk_write(blk, f->data + start, n);
    }
    persist_bitmap();
    persist_inode(fd);
}

static void write_sb(void) {
    mufs_sb_t sb;
    memset(&sb, 0, sizeof(sb));
    memcpy(sb.magic, MUFS_MAGIC, 4);
    sb.version = MUFS_VERSION;
    sb.block_size = MUFS_BLOCK_SIZE;
    sb.total_blocks = disk_blocks;
    sb.data_start = MUFS_DATA_BLOCK;
    sb.inode_count = FS_MAX_FILES;
    sb.dir_count = FS_MAX_DIRS;
    sb.generation = persist_gen;
    ata_write_bytes(super_offset, &sb, sizeof(sb));
}

/* Never replay or initialize an unrecognized disk. The host creates
 * opt-in data images with tools/make_mufs.py. */
static bool_t replay_metadata(uint32_t generation) {
    uint32_t jh[8];
    if (ata_read_bytes(MUFS_JH_BLOCK * MUFS_BLOCK_SIZE, jh, sizeof(jh)) !=
        (int)sizeof(jh)) return false;
    if (!jh[0]) return true;
    if (jh[0] != MUFS_J_MAGIC || jh[1] != generation) return false;
    if (ata_read_bytes(MUFS_JB_BLOCK * MUFS_BLOCK_SIZE, block_map,
                       sizeof(block_map)) != (int)sizeof(block_map) ||
        ata_read_bytes(MUFS_JI_BLOCK * MUFS_BLOCK_SIZE, inode_table,
                       sizeof(inode_table)) != (int)sizeof(inode_table) ||
        ata_read_bytes(MUFS_JD_BLOCK * MUFS_BLOCK_SIZE, dir_table,
                       sizeof(dir_table)) != (int)sizeof(dir_table)) return false;
    if (!blk_write(MUFS_BITMAP_BLOCK, block_map, sizeof(block_map)) ||
        !blk_write(MUFS_INODE_BLOCK, inode_table, sizeof(inode_table)) ||
        !blk_write(MUFS_DIR_BLOCK, dir_table, sizeof(dir_table))) return false;
    jh[0] = 0;
    if (!blk_write(MUFS_JH_BLOCK, jh, sizeof(jh))) return false;
    serial_write("[mufs] replayed metadata journal\n");
    return true;
}

void fs_persist_mount(void) {
    persist_active = false;
    persist_gen = 0;
    disk_blocks = 0;
    if (!ata_present()) return;

    uint32_t cap = ata_sector_count() / (MUFS_BLOCK_SIZE / 512u);
    if (cap > MUFS_TOTAL_BLOCKS) cap = MUFS_TOTAL_BLOCKS;

    mufs_sb_t sb;

    super_offset = 0;
    if (part_is_partitioned()) {
        /* Only our exact 16 MiB appliance has an MBR, a dedicated label,
         * no partitions and a second-sector superblock. */
        uint8_t sector[512];
        if (part_count() || ata_sector_count() != 32768 ||
            ata_read_bytes(0,sector,512) != 512 ||
            memcmp(sector+416,"MuOS-IDE-v1",12) != 0) return;
        for (int i = 446; i < 510; ++i) if (sector[i]) return;
        super_offset = 512;
    }
    if (ata_read_bytes(super_offset, &sb, sizeof(sb)) ==
            (int)sizeof(sb) &&
        memcmp(sb.magic, MUFS_MAGIC, 4) == 0 &&
        sb.version == MUFS_VERSION &&
        sb.block_size == MUFS_BLOCK_SIZE &&
        sb.total_blocks >= MUFS_DATA_BLOCK + 16 && sb.total_blocks <= cap &&
        sb.data_start == MUFS_DATA_BLOCK &&
        sb.inode_count == FS_MAX_FILES && sb.dir_count == FS_MAX_DIRS) {

        if (super_offset && sb.total_blocks != MUFS_TOTAL_BLOCKS) return;
        disk_blocks = sb.total_blocks;
        if (!replay_metadata(sb.generation)) return;
        if (ata_read_bytes(MUFS_BITMAP_BLOCK * MUFS_BLOCK_SIZE, block_map,
                           MUFS_BLOCK_SIZE) != (int)MUFS_BLOCK_SIZE) return;
        if (ata_read_bytes(MUFS_INODE_BLOCK * MUFS_BLOCK_SIZE, inode_table,
                           sizeof(inode_table)) != (int)sizeof(inode_table)) return;
        if (ata_read_bytes(MUFS_DIR_BLOCK * MUFS_BLOCK_SIZE, dir_table,
                           MUFS_BLOCK_SIZE) != (int)MUFS_BLOCK_SIZE) return;

        for (uint32_t i = 0; i < MUFS_DATA_BLOCK; ++i) if (!blk_used(i)) return;
        for (int i = 0; i < FS_MAX_FILES; i++) {
            const mufs_inode_t* ino =
                (const mufs_inode_t*)(inode_table + (uint32_t)i * MUFS_INODE_SIZE);
            memset(&files[i], 0, sizeof(files[i]));
            memcpy(files[i].name, ino->name, FS_MAX_NAME);
            files[i].name[FS_MAX_NAME - 1] = '\0';
            files[i].used    = (ino->flags & 1u) ? 1u : 0u;
            files[i].deleted = (ino->flags & 2u) ? 1u : 0u;
            files[i].size    = ino->size;
            if (files[i].size > FS_MAX_SIZE) goto bad_volume;
            for (int b = 0; b < FS_DIRECT_BLOCKS; b++) files[i].blocks[b] = ino->blocks[b];
            files[i].indirect = ino->indirect;
            files[i].atime = ino->atime;
            files[i].mtime = ino->mtime;
            files[i].ctime = ino->ctime;
            files[i].uid = ino->uid;
            files[i].gid = ino->gid;
            files[i].mode = ino->mode;

            if (files[i].deleted) {          /* stale unlinked slot: reclaim */
                files[i].used = 0;
                files[i].deleted = 0;
                files[i].size = 0;
                continue;
            }
            if (!files[i].used) continue;
            for (int b = 0; b < FS_DIRECT_BLOCKS; ++b) {
                uint32_t block = files[i].blocks[b];
                if (block && (block < MUFS_DATA_BLOCK || block >= disk_blocks ||
                              !blk_used(block))) goto bad_volume;
            }
            uint32_t indirect = files[i].indirect;
            if (indirect && (indirect < MUFS_DATA_BLOCK || indirect >= disk_blocks ||
                             !blk_used(indirect))) goto bad_volume;
            if (!files[i].size) continue;
            uint32_t need = (files[i].size + PAGE_SIZE - 1) & PAGE_MASK;
            void* buf = mm_alloc_pages(need / PAGE_SIZE);
            if (!buf) {
                serial_write("[mufs] out of memory loading ");
                serial_write(files[i].name);
                serial_write("\n");
                goto bad_volume;
            }
            memset(buf, 0, need);
            files[i].data = (char*)buf;
            files[i].capacity = need;
            uint32_t blocks = (files[i].size + MUFS_BLOCK_SIZE - 1) / MUFS_BLOCK_SIZE;
            for (uint32_t lb = 0; lb < blocks; lb++) {
                uint32_t blk = file_block_get(&files[i], lb);
                if (!blk) continue;
                uint32_t start = lb * MUFS_BLOCK_SIZE;
                uint32_t n = files[i].size - start;
                if (n > MUFS_BLOCK_SIZE) n = MUFS_BLOCK_SIZE;
                if (blk < MUFS_DATA_BLOCK || blk >= disk_blocks || !blk_used(blk) ||
                    ata_read_bytes(blk * MUFS_BLOCK_SIZE, files[i].data + start, n) != (int)n)
                    goto bad_volume;
            }
        }
        for (int i = 0; i < FS_MAX_DIRS; i++) {
            const mufs_dir_t* d =
                (const mufs_dir_t*)(dir_table + (uint32_t)i * MUFS_DIRENT_SIZE);
            memcpy(dirs[i].name, d->name, FS_MAX_NAME);
            dirs[i].name[FS_MAX_NAME - 1] = '\0';
            dirs[i].used = d->used;
            dirs[i].uid = d->uid;
            dirs[i].gid = d->gid;
            dirs[i].mode = d->mode;
        }
        persist_gen = sb.generation;
        persist_active = true;
    }
    return;
bad_volume:
    fs_init();
    disk_blocks = 0;
    serial_write("[mufs] invalid or unreadable volume, using RAM\n");
}

int fs_sync(void) {
    if (!persist_active) return 0;
    persist_gen++;
    write_sb();
    persist_meta();
    for (int i = 0; i < FS_MAX_FILES; i++) persist_file(i);
    return 0;
}

bool_t fs_persist_active(void) { return persist_active; }
uint32_t fs_persist_generation(void) { return persist_gen; }
