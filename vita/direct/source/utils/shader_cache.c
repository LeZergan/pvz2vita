/* Persistent shader-pair cache. See shader_cache.h.
 * Portable POSIX: scripts/check-shader-cache.py builds this file unchanged
 * and corrupts, truncates and interrupts every step of a store. */
#include "utils/shader_cache.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#ifdef PVZ2_SHADER_CACHE_HOST
void pvz2_shader_cache_test_step(const char *step);
#define SC_STEP(name) pvz2_shader_cache_test_step(name)
#else
#define SC_STEP(name) ((void)0)
#endif

#define SC_MAGIC "PVZ2SPC\x01"
#define SC_HEADER 32u
#define SC_TRAILER 8u
#define SC_CHECK_SEED 0x50565A3253504321ull
#define SC_PAIR_SEED 0x706169726B657921ull

static struct {
    int enabled, prepared; /* prepared: 0 not yet, 1 ready, -1 failed */
    unsigned files;
    uint64_t build_key;
    pvz2_shader_blob_check_fn check;
    char root[160];
    char dir[192];
    Pvz2ShaderCacheStats stats;
} sc;

uint64_t pvz2_shader_cache_hash(uint64_t seed, const void *data, size_t len) {
    /* FNV-1a 64 with a caller seed; inputs are a few KiB per link. */
    const unsigned char *p = (const unsigned char *)data;
    uint64_t h = 0xcbf29ce484222325ull ^ seed;
    for (size_t i = 0; i < len; ++i) {
        h ^= p[i];
        h *= 0x100000001b3ull;
    }
    return h;
}

static void put32(unsigned char *p, uint32_t v) {
    p[0] = (unsigned char)v; p[1] = (unsigned char)(v >> 8);
    p[2] = (unsigned char)(v >> 16); p[3] = (unsigned char)(v >> 24);
}
static uint32_t get32(const unsigned char *p) {
    return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}
static void put64(unsigned char *p, uint64_t v) { put32(p, (uint32_t)v); put32(p + 4, (uint32_t)(v >> 32)); }
static uint64_t get64(const unsigned char *p) { return (uint64_t)get32(p) | (uint64_t)get32(p + 4) << 32; }
static size_t pad8(size_t n) { return (n + 7u) & ~(size_t)7u; }

void pvz2_shader_cache_configure(const char *root, uint64_t build_key,
                                 pvz2_shader_blob_check_fn check) {
    memset(&sc, 0, sizeof(sc));
    if (!root || !check) return;
    size_t len = strlen(root);
    while (len && root[len - 1] == '/') --len;
    if (!len || len >= sizeof(sc.root)) return;
    memcpy(sc.root, root, len);
    sc.root[len] = '\0';
    snprintf(sc.dir, sizeof(sc.dir), "%s/%016llx", sc.root, (unsigned long long)build_key);
    sc.build_key = build_key;
    sc.check = check;
    sc.enabled = 1;
}

void pvz2_shader_cache_disable(void) { sc.enabled = 0; }
int pvz2_shader_cache_enabled(void) { return sc.enabled; }

void pvz2_shader_cache_take_stats(Pvz2ShaderCacheStats *out) {
    if (out) *out = sc.stats;
    memset(&sc.stats, 0, sizeof(sc.stats));
}

static uint64_t pair_key(const char *v, size_t vl, const char *f, size_t fl) {
    unsigned char len[4];
    put32(len, (uint32_t)vl);
    uint64_t h = pvz2_shader_cache_hash(SC_PAIR_SEED ^ sc.build_key, len, sizeof(len));
    h = pvz2_shader_cache_hash(h, v, vl);
    return pvz2_shader_cache_hash(h, f, fl);
}

static int entry_path(char *out, size_t size, uint64_t key, const char *ext) {
    int n = snprintf(out, size, "%s/%016llx.%s", sc.dir, (unsigned long long)key, ext);
    return n > 0 && (size_t)n < size;
}

static int read_all(int fd, void *buf, size_t len) {
    unsigned char *p = (unsigned char *)buf;
    while (len) {
        ssize_t n = read(fd, p, len);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return 0;
        p += n; len -= (size_t)n;
    }
    return 1;
}

static int write_all(int fd, const void *buf, size_t len) {
    const unsigned char *p = (const unsigned char *)buf;
    while (len) {
        ssize_t n = write(fd, p, len);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return 0;
        p += n; len -= (size_t)n;
    }
    return 1;
}

int pvz2_shader_cache_load(const char *v, size_t vl, const char *f, size_t fl,
                           Pvz2ShaderCacheEntry *out) {
    if (out) memset(out, 0, sizeof(*out));
    if (!sc.enabled || !v || !f || !out || !vl || !fl ||
        vl > PVZ2_SHADER_CACHE_MAX_PART || fl > PVZ2_SHADER_CACHE_MAX_PART) return 0;
    char path[256];
    const uint64_t key = pair_key(v, vl, f, fl);
    if (!entry_path(path, sizeof(path), key, "spc")) return 0;
    int fd = open(path, O_RDONLY);
    if (fd < 0) { ++sc.stats.misses; return 0; }
    struct stat st;
    unsigned char *buf = NULL;
    int ok = fstat(fd, &st) == 0 && st.st_size > (off_t)(SC_HEADER + SC_TRAILER) &&
             st.st_size <= (off_t)(SC_HEADER + SC_TRAILER + 4u * (PVZ2_SHADER_CACHE_MAX_PART + 8u));
    const size_t size = ok ? (size_t)st.st_size : 0;
    if (ok) ok = (buf = (unsigned char *)malloc(size)) != NULL && read_all(fd, buf, size);
    close(fd);
    if (!ok) {
        /* An allocation failure says nothing about the file; keep it. */
        if (buf || !size) { ++sc.stats.rejected; unlink(path); }
        free(buf);
        return 0;
    }
    const uint32_t vb = get32(buf + 16), fb = get32(buf + 20), vs = get32(buf + 24), fs = get32(buf + 28);
    ok = !memcmp(buf, SC_MAGIC, 8) && get64(buf + 8) == sc.build_key &&
         vb && fb && vs && fs && vb <= PVZ2_SHADER_CACHE_MAX_PART && fb <= PVZ2_SHADER_CACHE_MAX_PART &&
         vs <= PVZ2_SHADER_CACHE_MAX_PART && fs <= PVZ2_SHADER_CACHE_MAX_PART;
    const size_t body = ok ? SC_HEADER + pad8(vb) + pad8(fb) + (size_t)vs + fs : 0;
    ok = ok && body + SC_TRAILER == size &&
         get64(buf + body) == pvz2_shader_cache_hash(SC_CHECK_SEED, buf, body);
    if (ok) {
        const unsigned char *src = buf + SC_HEADER + pad8(vb) + pad8(fb);
        /* An intact entry for a different source pair with the same 64-bit
         * key is a miss, not corruption: keep it for the pair that owns it. */
        if (vs != vl || fs != fl || memcmp(src, v, vl) || memcmp(src + vl, f, fl)) {
            free(buf);
            ++sc.stats.misses;
            return 0;
        }
    }
    if (ok) ok = sc.check(buf + SC_HEADER, vb, 0) && sc.check(buf + SC_HEADER + pad8(vb), fb, 1);
    if (!ok) {
        free(buf);
        ++sc.stats.rejected;
        unlink(path);
        return 0;
    }
    out->buffer = buf;
    out->vertex = buf + SC_HEADER;
    out->vertex_len = vb;
    out->fragment = buf + SC_HEADER + pad8(vb);
    out->fragment_len = fb;
    ++sc.stats.hits;
    return 1;
}

void pvz2_shader_cache_release(Pvz2ShaderCacheEntry *e) {
    if (!e) return;
    free(e->buffer);
    memset(e, 0, sizeof(*e));
}

static void remove_tree(const char *path) {
    DIR *d = opendir(path);
    if (!d) { unlink(path); return; }
    struct dirent *ent;
    char child[320];
    while ((ent = readdir(d)) != NULL) {
        if (!strcmp(ent->d_name, ".") || !strcmp(ent->d_name, "..")) continue;
        if (snprintf(child, sizeof(child), "%s/%s", path, ent->d_name) < (int)sizeof(child))
            unlink(child);  /* entries are files; a nested directory is left alone */
    }
    closedir(d);
    rmdir(path);
}

static int ends_with(const char *s, const char *suffix) {
    size_t a = strlen(s), b = strlen(suffix);
    return a >= b && !memcmp(s + a - b, suffix, b);
}

/* First store of a session: create the directory, drop other build keys and
 * interrupted temporary files, and count entries against the file cap. */
static int prepare_dir(void) {
    if (sc.prepared) return sc.prepared > 0 && sc.files < PVZ2_SHADER_CACHE_MAX_FILES;
    sc.prepared = -1;
    if (mkdir(sc.root, 0777) != 0 && errno != EEXIST) return 0;
    const char *leaf = sc.dir + strlen(sc.root) + 1;
    DIR *d = opendir(sc.root);
    if (d) {
        struct dirent *ent;
        char child[320];
        while ((ent = readdir(d)) != NULL) {
            if (!strcmp(ent->d_name, ".") || !strcmp(ent->d_name, "..") || !strcmp(ent->d_name, leaf)) continue;
            if (snprintf(child, sizeof(child), "%s/%s", sc.root, ent->d_name) < (int)sizeof(child))
                remove_tree(child);
        }
        closedir(d);
    }
    if (mkdir(sc.dir, 0777) != 0 && errno != EEXIST) return 0;
    unsigned files = 0;
    d = opendir(sc.dir);
    if (!d) return 0;
    struct dirent *ent;
    char child[320];
    while ((ent = readdir(d)) != NULL) {
        if (ends_with(ent->d_name, ".tmp")) {
            if (snprintf(child, sizeof(child), "%s/%s", sc.dir, ent->d_name) < (int)sizeof(child))
                unlink(child);
        } else if (ends_with(ent->d_name, ".spc")) {
            ++files;
        }
    }
    closedir(d);
    sc.prepared = 1;
    sc.files = files;
    return files < PVZ2_SHADER_CACHE_MAX_FILES;
}

int pvz2_shader_cache_store(const char *v, size_t vl, const char *f, size_t fl,
                            const void *vb, size_t vbl, const void *fb, size_t fbl) {
    if (!sc.enabled || !v || !f || !vb || !fb || !vl || !fl || !vbl || !fbl ||
        vl > PVZ2_SHADER_CACHE_MAX_PART || fl > PVZ2_SHADER_CACHE_MAX_PART ||
        vbl > PVZ2_SHADER_CACHE_MAX_PART || fbl > PVZ2_SHADER_CACHE_MAX_PART) return 0;
    /* Never persist something a later load would reject. */
    if (!sc.check(vb, vbl, 0) || !sc.check(fb, fbl, 1)) { ++sc.stats.store_failed; return 0; }
    if (!prepare_dir()) { ++sc.stats.store_failed; return 0; }
    const uint64_t key = pair_key(v, vl, f, fl);
    char path[256], tmp[256];
    if (!entry_path(path, sizeof(path), key, "spc") || !entry_path(tmp, sizeof(tmp), key, "tmp")) return 0;
    const size_t body = SC_HEADER + pad8(vbl) + pad8(fbl) + vl + fl;
    unsigned char *buf = (unsigned char *)calloc(1, body + SC_TRAILER);
    if (!buf) { ++sc.stats.store_failed; return 0; }
    memcpy(buf, SC_MAGIC, 8);
    put64(buf + 8, sc.build_key);
    put32(buf + 16, (uint32_t)vbl); put32(buf + 20, (uint32_t)fbl);
    put32(buf + 24, (uint32_t)vl); put32(buf + 28, (uint32_t)fl);
    unsigned char *p = buf + SC_HEADER;
    memcpy(p, vb, vbl); p += pad8(vbl);
    memcpy(p, fb, fbl); p += pad8(fbl);
    memcpy(p, v, vl); p += vl;
    memcpy(p, f, fl);
    put64(buf + body, pvz2_shader_cache_hash(SC_CHECK_SEED, buf, body));

    int ok = 0;
    int fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC, 0666);
    if (fd >= 0) {
        const size_t half = (body + SC_TRAILER) / 2;
        ok = write_all(fd, buf, half);
        SC_STEP("write-half");
        ok = ok && write_all(fd, buf + half, body + SC_TRAILER - half) && fsync(fd) == 0;
        ok = close(fd) == 0 && ok;
        SC_STEP("tmp-synced");
        ok = ok && rename(tmp, path) == 0;
        SC_STEP("renamed");
        if (!ok) unlink(tmp);
    }
    free(buf);
    if (!ok) { ++sc.stats.store_failed; return 0; }
    ++sc.stats.stored;
    ++sc.files;
    return 1;
}
