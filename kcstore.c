/* kcstore.c: the shortcut settings live in a data block of the executable.
 *
 * The block below is initialised data, so it sits in the file as well as in
 * memory: loading needs no file at all (the loader mapped it), and saving
 * finds the block in the file by its magic, patches it, and replaces the
 * executable with the patched copy:
 *   - Linux: written beside it, then rename() over it (a running program's
 *     file cannot be written, but it can be replaced; the process keeps
 *     the old inode until it exits);
 *   - Windows: the running .exe cannot be written or deleted but can be
 *     renamed: abyss.exe -> abyss.exe.old, the new copy takes its name,
 *     and the next start removes the .old.
 * No ncurses here (see kcstore.h). */
#ifdef _WIN32
#  include <windows.h>
#endif
#include "kcstore.h"
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#ifndef _WIN32
#  include <unistd.h>
#  include <fcntl.h>
#  include <sys/stat.h>
#endif

typedef struct {
    unsigned char magic[16];
    uint32_t      version;
    uint32_t      count;
    int32_t       pairs[KCSTORE_SLOTS][2];
    uint32_t      check;
} KcBlob;

/* The magic exists only here (the search below reads it from this very
 * block, never from a second literal), so the file holds it exactly once. */
__attribute__((used, aligned(16)))
volatile KcBlob kc_blob = {
    { 'A','B','Y','S','S','-','K','E','Y','C','F','G', 0x7f, 0x13, 0x5a, 0xc3 },
    1, 0, { { 0, 0 } }, 0
};

static char exe_path[4096];

static uint32_t blob_check(const KcBlob *b) {
    uint32_t h = 2166136261u;                         /* FNV-1a over count + pairs */
    const unsigned char *p = (const unsigned char *)&b->count;
    size_t n = sizeof b->count + sizeof b->pairs;
    for (size_t i = 0; i < n; i++) { h ^= p[i]; h *= 16777619u; }
    return h ^ 0x5eedu;
}

void kcstore_init(void) {
#ifdef _WIN32
    DWORD n = GetModuleFileNameA(NULL, exe_path, sizeof exe_path);
    if (n == 0 || n >= sizeof exe_path) { exe_path[0] = '\0'; return; }
    char old[4200];
    snprintf(old, sizeof old, "%s.old", exe_path);
    DeleteFileA(old);                                 /* left by the last save */
#else
    ssize_t n = readlink("/proc/self/exe", exe_path, sizeof exe_path - 1);
    exe_path[n > 0 ? n : 0] = '\0';
#endif
}

const char *kcstore_path(void) { return exe_path; }

int kcstore_load(int pairs[][2], int max) {
    KcBlob b;
    memcpy(&b, (const void *)&kc_blob, sizeof b);
    if (b.version != 1 || b.count > KCSTORE_SLOTS || b.check != blob_check(&b)) return 0;
    int n = (int)b.count < max ? (int)b.count : max;
    for (int i = 0; i < n; i++) { pairs[i][0] = b.pairs[i][0]; pairs[i][1] = b.pairs[i][1]; }
    return n;
}

static unsigned char *read_all(const char *path, size_t *len) {
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    unsigned char *buf = NULL;
    size_t cap = 0, n = 0;
    for (;;) {
        if (n == cap) {
            cap = cap ? cap * 2 : 1 << 22;
            unsigned char *nb = realloc(buf, cap);
            if (!nb) { free(buf); fclose(f); return NULL; }
            buf = nb;
        }
        size_t r = fread(buf + n, 1, cap - n, f);
        n += r;
        if (r == 0) break;
    }
    bool bad = ferror(f);
    fclose(f);
    if (bad) { free(buf); return NULL; }
    *len = n;
    return buf;
}

static bool write_all(FILE *f, const unsigned char *p, size_t n) {
    return fwrite(p, 1, n, f) == n;
}

bool kcstore_save(const int pairs[][2], int n, char *err, size_t esz) {
    if (!exe_path[0]) { snprintf(err, esz, "cannot find the abyss executable"); return false; }
    if (n < 0 || n > KCSTORE_SLOTS) { snprintf(err, esz, "too many shortcuts"); return false; }

    KcBlob b;
    memcpy(&b, (const void *)&kc_blob, sizeof b);     /* the magic, from memory */
    memset(b.pairs, 0, sizeof b.pairs);
    b.version = 1;
    b.count = (uint32_t)n;
    for (int i = 0; i < n; i++) { b.pairs[i][0] = pairs[i][0]; b.pairs[i][1] = pairs[i][1]; }
    b.check = blob_check(&b);

    size_t len = 0;
    unsigned char *img = read_all(exe_path, &len);
    if (!img) { snprintf(err, esz, "cannot read %.300s: %s", exe_path, strerror(errno)); return false; }
    size_t at = 0;
    int found = 0;
    for (size_t i = 0; i + sizeof b <= len; i += 16) { /* the block is 16-aligned in the file too */
        if (!memcmp(img + i, b.magic, sizeof b.magic)) { at = i; found++; }
    }
    if (found == 0) {                                 /* aligned differently: byte by byte */
        for (size_t i = 0; i + sizeof b <= len; i++)
            if (!memcmp(img + i, b.magic, sizeof b.magic)) { at = i; found++; }
    }
    if (found != 1) {
        free(img);
        snprintf(err, esz, "settings block %s in %.300s", found ? "not unique" : "not found", exe_path);
        return false;
    }
    memcpy(img + at, &b, sizeof b);

#ifdef _WIN32
    char tmp[4200], old[4200];
    snprintf(tmp, sizeof tmp, "%s.new", exe_path);
    snprintf(old, sizeof old, "%s.old", exe_path);
    FILE *f = fopen(tmp, "wb");
    if (!f) { free(img); snprintf(err, esz, "cannot write beside %.300s: %s", exe_path, strerror(errno)); return false; }
    bool ok = write_all(f, img, len);
    ok = (fclose(f) == 0) && ok;
    free(img);
    if (!ok) { DeleteFileA(tmp); snprintf(err, esz, "write failed: %s", strerror(errno)); return false; }
    DeleteFileA(old);
    if (!MoveFileExA(exe_path, old, MOVEFILE_REPLACE_EXISTING)) {
        DeleteFileA(tmp);
        snprintf(err, esz, "cannot rename %.300s (error %lu)", exe_path, (unsigned long)GetLastError());
        return false;
    }
    if (!MoveFileExA(tmp, exe_path, MOVEFILE_REPLACE_EXISTING)) {
        unsigned long e = GetLastError();
        MoveFileExA(old, exe_path, MOVEFILE_REPLACE_EXISTING);   /* put it back */
        DeleteFileA(tmp);
        snprintf(err, esz, "cannot replace %.300s (error %lu)", exe_path, e);
        return false;
    }
    return true;
#else
    struct stat st;
    if (stat(exe_path, &st) != 0) { free(img); snprintf(err, esz, "%.300s: %s", exe_path, strerror(errno)); return false; }
    char tmp[4200];
    snprintf(tmp, sizeof tmp, "%s.kcXXXXXX", exe_path);
    int fd = mkstemp(tmp);
    if (fd < 0) {
        free(img);
        snprintf(err, esz, "cannot write in the folder of %.300s: %s", exe_path, strerror(errno));
        return false;
    }
    FILE *f = fdopen(fd, "wb");
    bool ok = f && write_all(f, img, len);
    free(img);
    if (f) {
        ok = (fflush(f) == 0) && ok;
        ok = (fchmod(fd, st.st_mode & 07777) == 0) && ok;
        ok = (fsync(fd) == 0) && ok;
        ok = (fclose(f) == 0) && ok;
    } else close(fd);
    if (!ok || rename(tmp, exe_path) != 0) {
        int e = errno;
        unlink(tmp);
        snprintf(err, esz, "cannot replace %.300s: %s", exe_path, strerror(e));
        return false;
    }
    return true;
#endif
}
