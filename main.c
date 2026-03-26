/*
 * bplist_switcher - recursively finds Info.plist files and sets
 * ShowInSwitchBoard = true if it was previously false.
 *
 * Binary plist format (Apple): magic "bplist00"
 *   - Objects encoded in a table
 *   - Trailer (last 32 bytes) gives offset table info and root object
 *
 * Compile for arm64 iOS:
 *   xcrun --sdk iphoneos clang main.c -arch arm64 -mios-version-min=7.0 -o switcher
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <dirent.h>
#include <sys/stat.h>
#include <fcntl.h>
#include <unistd.h>
#include <errno.h>

/* -------------------------------------------------------------------------
 * Byte-swap helpers (plist is big-endian)
 * ---------------------------------------------------------------------- */
static uint16_t be16(const uint8_t *p) {
    return (uint16_t)((p[0] << 8) | p[1]);
}
static uint32_t be32(const uint8_t *p) {
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
           ((uint32_t)p[2] <<  8) |  (uint32_t)p[3];
}
static uint64_t be64(const uint8_t *p) {
    uint64_t v = 0;
    for (int i = 0; i < 8; i++) v = (v << 8) | p[i];
    return v;
}

/* -------------------------------------------------------------------------
 * Binary plist trailer (last 32 bytes)
 * ---------------------------------------------------------------------- */
typedef struct {
    uint8_t  unused[5];
    uint8_t  sort_version;
    uint8_t  offset_int_size;   /* bytes per entry in offset table */
    uint8_t  object_ref_size;   /* bytes per object reference */
    uint64_t num_objects;
    uint64_t top_object;
    uint64_t offset_table_offset;
} BPTrailer;

/* -------------------------------------------------------------------------
 * Read variable-width integer from offset table / trailer fields
 * ---------------------------------------------------------------------- */
static uint64_t read_sized_int(const uint8_t *p, uint8_t size) {
    uint64_t v = 0;
    for (uint8_t i = 0; i < size; i++) v = (v << 8) | p[i];
    return v;
}

/* -------------------------------------------------------------------------
 * Decode object byte-count for string/data marker nibbles
 * count_or_ff: low nibble of marker byte (0x0f means "next int gives size")
 * Returns size and advances *pos past any extended-length integer.
 * ---------------------------------------------------------------------- */
static uint64_t decode_count(const uint8_t *buf, uint64_t bufsz,
                              uint64_t *pos, uint8_t nibble) {
    if (nibble != 0x0f) return nibble;
    /* extended: next byte is 0x1N where N = power-of-2 byte count */
    if (*pos >= bufsz) return 0;
    uint8_t intmarker = buf[(*pos)++];
    if ((intmarker & 0xf0) != 0x10) return 0;
    uint8_t nbytes = (uint8_t)(1 << (intmarker & 0x0f));
    if (*pos + nbytes > bufsz) return 0;
    uint64_t count = read_sized_int(buf + *pos, nbytes);
    *pos += nbytes;
    return count;
}

/* -------------------------------------------------------------------------
 * Parse trailer from the last 32 bytes of the buffer
 * ---------------------------------------------------------------------- */
static int parse_trailer(const uint8_t *buf, size_t len, BPTrailer *t) {
    if (len < 40) return 0; /* magic(8) + min content + trailer(32) */
    const uint8_t *tp = buf + len - 32;
    memcpy(t->unused, tp, 5);
    t->sort_version        = tp[5];
    t->offset_int_size     = tp[6];
    t->object_ref_size     = tp[7];
    t->num_objects         = be64(tp + 8);
    t->top_object          = be64(tp + 16);
    t->offset_table_offset = be64(tp + 24);
    return (t->offset_int_size >= 1 && t->offset_int_size <= 8 &&
            t->object_ref_size >= 1 && t->object_ref_size <= 8);
}

/* -------------------------------------------------------------------------
 * Get the file offset of object at index i
 * ---------------------------------------------------------------------- */
static uint64_t object_offset(const uint8_t *buf, size_t len,
                               const BPTrailer *t, uint64_t idx) {
    uint64_t table_pos = t->offset_table_offset + idx * t->offset_int_size;
    if (table_pos + t->offset_int_size > len) return 0;
    return read_sized_int(buf + table_pos, t->offset_int_size);
}

/* -------------------------------------------------------------------------
 * Read object reference (idx) from buf at pos, advance pos
 * ---------------------------------------------------------------------- */
static uint64_t read_ref(const uint8_t *buf, size_t len,
                         uint64_t *pos, uint8_t ref_size) {
    if (*pos + ref_size > len) return UINT64_MAX;
    uint64_t v = read_sized_int(buf + *pos, ref_size);
    *pos += ref_size;
    return v;
}

/* -------------------------------------------------------------------------
 * Read a UTF-8 / ASCII string object; returns malloc'd copy or NULL
 * ---------------------------------------------------------------------- */
static char *read_string_obj(const uint8_t *buf, size_t len, uint64_t off) {
    if (off >= len) return NULL;
    uint8_t marker = buf[off];
    uint8_t hi = marker >> 4;
    uint8_t lo = marker & 0x0f;

    /* 0x5N = ASCII string, 0x6N = UTF-16 (we only handle ASCII/UTF-8) */
    if (hi != 0x05 && hi != 0x06) return NULL;

    uint64_t pos = off + 1;
    uint64_t count = decode_count(buf, len, &pos, lo);

    if (hi == 0x06) {
        /* UTF-16BE: convert to narrow ASCII (BMP, low half only) */
        if (pos + count * 2 > len) return NULL;
        char *s = malloc(count + 1);
        if (!s) return NULL;
        for (uint64_t i = 0; i < count; i++) {
            uint16_t cp = be16(buf + pos + i * 2);
            s[i] = (cp < 128) ? (char)cp : '?';
        }
        s[count] = '\0';
        return s;
    }

    if (pos + count > len) return NULL;
    char *s = malloc(count + 1);
    if (!s) return NULL;
    memcpy(s, buf + pos, count);
    s[count] = '\0';
    return s;
}

/* -------------------------------------------------------------------------
 * Check if object at index idx is the boolean 'false' (0x08)
 * Returns 1 if true, 0 otherwise.
 * ---------------------------------------------------------------------- */
static int is_bool_false(const uint8_t *buf, size_t len,
                         const BPTrailer *t, uint64_t idx) {
    uint64_t off = object_offset(buf, len, t, idx);
    if (off >= len) return 0;
    return buf[off] == 0x08;
}

/* -------------------------------------------------------------------------
 * Patch: overwrite the single byte at object_offset(idx) with 0x09 (true)
 * ---------------------------------------------------------------------- */
static int patch_bool_true(uint8_t *buf, size_t len,
                           const BPTrailer *t, uint64_t idx) {
    uint64_t off = object_offset(buf, len, t, idx);
    if (off >= len) return 0;
    buf[off] = 0x09;
    return 1;
}

/* -------------------------------------------------------------------------
 * Walk a dict object; find the value index for key "ShowInSwitchBoard"
 * Returns UINT64_MAX if not found.
 * ---------------------------------------------------------------------- */
static uint64_t find_dict_value(const uint8_t *buf, size_t len,
                                const BPTrailer *t, uint64_t dict_idx) {
    uint64_t off = object_offset(buf, len, t, dict_idx);
    if (off >= len) return UINT64_MAX;

    uint8_t marker = buf[off];
    if ((marker & 0xf0) != 0xd0) return UINT64_MAX; /* not a dict */

    uint64_t pos = off + 1;
    uint64_t count = decode_count(buf, len, &pos, marker & 0x0f);

    /* keys come first (count refs), then values (count refs) */
    uint64_t keys_start = pos;
    for (uint64_t i = 0; i < count; i++) {
        uint64_t key_idx = read_ref(buf, len, &pos, t->object_ref_size);
        if (key_idx == UINT64_MAX) break;
        char *key = read_string_obj(buf, len,
                        object_offset(buf, len, t, key_idx));
        if (key && strcmp(key, "ShowInSwitchBoard") == 0) {
            free(key);
            /* value index is at keys_start + count*ref_size + i*ref_size */
            uint64_t val_pos = keys_start
                               + count * t->object_ref_size
                               + i   * t->object_ref_size;
            return read_ref(buf, len, &val_pos, t->object_ref_size);
        }
        free(key);
    }
    return UINT64_MAX;
}

/* -------------------------------------------------------------------------
 * Process one file: read, check, patch in-place if needed.
 * Preserves permissions/ownership by writing back to the same fd.
 * Does NOT follow symlinks (uses lstat).
 * ---------------------------------------------------------------------- */
static void process_plist(const char *path) {
    /* lstat so we never follow symlinks */
    struct stat st;
    if (lstat(path, &st) != 0) {
        fprintf(stderr, "lstat %s: %s\n", path, strerror(errno));
        return;
    }
    if (S_ISLNK(st.st_mode)) {
        /* skip symlinks entirely */
        return;
    }
    if (!S_ISREG(st.st_mode)) return;

    int fd = open(path, O_RDWR);
    if (fd < 0) {
        fprintf(stderr, "open %s: %s\n", path, strerror(errno));
        return;
    }

    size_t len = (size_t)st.st_size;
    if (len < 40) { close(fd); return; }

    uint8_t *buf = malloc(len);
    if (!buf) { close(fd); return; }

    ssize_t n = read(fd, buf, len);
    if (n != (ssize_t)len) {
        free(buf); close(fd); return;
    }

    /* Verify magic */
    if (memcmp(buf, "bplist00", 8) != 0) {
        free(buf); close(fd); return;
    }

    BPTrailer t;
    if (!parse_trailer(buf, len, &t)) {
        free(buf); close(fd); return;
    }

    /* The root object should be a dict */
    uint64_t val_idx = find_dict_value(buf, len, &t, t.top_object);
    if (val_idx == UINT64_MAX) {
        free(buf); close(fd); return;
    }

    if (!is_bool_false(buf, len, &t, val_idx)) {
        /* Already true (or not a bool) — nothing to do */
        free(buf); close(fd); return;
    }

    patch_bool_true(buf, len, &t, val_idx);

    /* Write back: seek to start, write full buffer */
    if (lseek(fd, 0, SEEK_SET) != 0) {
        fprintf(stderr, "lseek %s: %s\n", path, strerror(errno));
        free(buf); close(fd); return;
    }
    ssize_t w = write(fd, buf, len);
    if (w != (ssize_t)len) {
        fprintf(stderr, "write %s: %s\n", path, strerror(errno));
    } else {
        printf("Patched: %s\n", path);
    }

    free(buf);
    close(fd);
}

/* -------------------------------------------------------------------------
 * Recurse directory; skip symlinks to directories.
 * ---------------------------------------------------------------------- */
static void recurse(const char *dirpath) {
    DIR *d = opendir(dirpath);
    if (!d) {
        fprintf(stderr, "opendir %s: %s\n", dirpath, strerror(errno));
        return;
    }

    struct dirent *ent;
    while ((ent = readdir(d)) != NULL) {
        if (strcmp(ent->d_name, ".") == 0 || strcmp(ent->d_name, "..") == 0)
            continue;

        /* Build full path */
        size_t plen = strlen(dirpath) + 1 + strlen(ent->d_name) + 1;
        char *full = malloc(plen);
        if (!full) continue;
        snprintf(full, plen, "%s/%s", dirpath, ent->d_name);

        struct stat st;
        if (lstat(full, &st) != 0) {
            free(full); continue;
        }

        if (S_ISLNK(st.st_mode)) {
            /* Never follow symlinks */
            free(full); continue;
        }

        if (S_ISDIR(st.st_mode)) {
            recurse(full);
        } else if (S_ISREG(st.st_mode) &&
                   strcmp(ent->d_name, "Info.plist") == 0) {
            process_plist(full);
        }

        free(full);
    }

    closedir(d);
}

/* -------------------------------------------------------------------------
 * Entry point
 * ---------------------------------------------------------------------- */
int main(int argc, char *argv[]) {
    if (argc != 2) {
        fprintf(stderr, "Usage: %s <search-path>\n", argv[0]);
        return 1;
    }

    struct stat st;
    if (lstat(argv[1], &st) != 0) {
        fprintf(stderr, "lstat %s: %s\n", argv[1], strerror(errno));
        return 1;
    }

    if (S_ISDIR(st.st_mode)) {
        recurse(argv[1]);
    } else if (S_ISREG(st.st_mode)) {
        process_plist(argv[1]);
    } else {
        fprintf(stderr, "%s is not a file or directory\n", argv[1]);
        return 1;
    }

    return 0;
}
