/* Host check for utils/shader_cache.c: a load must return exactly the stored
 * binaries for the exact source pair, or nothing. Corrupt every byte, truncate
 * at every length, kill the process at every store step, change the build key,
 * collide two pairs on one file and fill the cache. */
#define _GNU_SOURCE
#include "utils/shader_cache.h"
#include <assert.h>
#include <dirent.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

static const char *g_crash_at;
void pvz2_shader_cache_test_step(const char *step) {
    if (g_crash_at && !strcmp(g_crash_at, step)) _exit(42);
}

static char root[256];
static int g_check_calls, g_check_reject;

/* Stand-in for the GXP check: stage tag plus a self-describing length. */
static int check(const void *blob, size_t len, int fragment) {
    ++g_check_calls;
    if (g_check_reject) return 0;
    const unsigned char *b = (const unsigned char *)blob;
    assert(((uintptr_t)blob & 7u) == 0);
    return len >= 2 && b[0] == (fragment ? 'F' : 'V') && b[1] == (unsigned char)(len & 0xff);
}

static void make_bin(unsigned char *out, size_t len, int fragment, unsigned seed) {
    out[0] = fragment ? 'F' : 'V';
    out[1] = (unsigned char)(len & 0xff);
    for (size_t i = 2; i < len; ++i) out[i] = (unsigned char)(seed * 131u + i * 7u);
}

static const char *VS = "attribute vec4 p; varying mediump vec2 t; void main(){gl_Position=p;}";
static const char *FS = "varying mediump vec2 t; uniform sampler2D s; void main(){gl_FragColor=texture2D(s,t);}";
static unsigned char vb[333], fb[517];

static int store(const char *v, const char *f) {
    return pvz2_shader_cache_store(v, strlen(v), f, strlen(f), vb, sizeof vb, fb, sizeof fb);
}
/* 1 = exact hit with the stored binaries, 0 = miss; aborts on a wrong hit. */
static int load(const char *v, const char *f) {
    Pvz2ShaderCacheEntry e;
    if (!pvz2_shader_cache_load(v, strlen(v), f, strlen(f), &e)) {
        assert(!e.buffer);
        return 0;
    }
    assert(e.vertex_len == sizeof vb && !memcmp(e.vertex, vb, sizeof vb));
    assert(e.fragment_len == sizeof fb && !memcmp(e.fragment, fb, sizeof fb));
    pvz2_shader_cache_release(&e);
    return 1;
}

static void wipe(void) {
    char cmd[400];
    snprintf(cmd, sizeof cmd, "rm -rf '%s'", root);
    if (system(cmd)) exit(2);
}
static void configure(uint64_t key) { pvz2_shader_cache_configure(root, key, check); }

/* Path of the single entry (or temporary file) in the current key dir. */
static int find_entry(char *out, size_t size, const char *suffix, int *count) {
    char dir[600];
    DIR *d;
    int found = 0, n = 0;
    struct dirent *e;
    DIR *r = opendir(root);
    if (!r) { if (count) *count = 0; return 0; }
    while ((e = readdir(r))) {
        if (e->d_name[0] == '.') continue;
        snprintf(dir, sizeof dir, "%s/%s", root, e->d_name);
        if (!(d = opendir(dir))) continue;
        struct dirent *f;
        while ((f = readdir(d))) {
            size_t l = strlen(f->d_name), s = strlen(suffix);
            if (l > s && !strcmp(f->d_name + l - s, suffix)) {
                ++n;
                if (!found) { snprintf(out, size, "%s/%s", dir, f->d_name); found = 1; }
            }
        }
        closedir(d);
    }
    closedir(r);
    if (count) *count = n;
    return found;
}
static int count_dirs(void) {
    DIR *r = opendir(root);
    struct dirent *e;
    int n = 0;
    if (!r) return 0;
    while ((e = readdir(r))) if (e->d_name[0] != '.') ++n;
    closedir(r);
    return n;
}
static size_t read_file(const char *path, unsigned char **out) {
    FILE *f = fopen(path, "rb");
    assert(f);
    fseek(f, 0, SEEK_END);
    long n = ftell(f);
    fseek(f, 0, SEEK_SET);
    *out = malloc((size_t)n);
    assert(fread(*out, 1, (size_t)n, f) == (size_t)n);
    fclose(f);
    return (size_t)n;
}
static void write_file(const char *path, const unsigned char *data, size_t n) {
    FILE *f = fopen(path, "wb");
    assert(f && fwrite(data, 1, n, f) == n);
    fclose(f);
}

int main(int argc, char **argv) {
    assert(argc == 2);
    snprintf(root, sizeof root, "%s", argv[1]);
    make_bin(vb, sizeof vb, 0, 1);
    make_bin(fb, sizeof fb, 1, 2);
    Pvz2ShaderCacheStats st;
    char path[1000];
    int n;

    /* Disabled until configured; a store then a load round-trips exactly. */
    wipe();
    pvz2_shader_cache_configure(NULL, 1, check);
    assert(!pvz2_shader_cache_enabled() && !store(VS, FS) && !load(VS, FS));
    configure(0x1111);
    assert(!load(VS, FS));
    assert(store(VS, FS) && load(VS, FS));
    pvz2_shader_cache_take_stats(&st);
    assert(st.hits == 1 && st.misses == 1 && st.stored == 1 && !st.rejected);

    /* Exact pair only: other stage contents, swapped stages, one extra byte. */
    assert(!load(FS, VS) && !load(VS, "x") && !load("x", FS));
    char longer[256];
    snprintf(longer, sizeof longer, "%s ", FS);
    assert(!load(VS, longer));
    assert(find_entry(path, sizeof path, ".spc", &n) && n == 1);

    /* Every single-byte corruption is rejected and the file deleted. */
    unsigned char *good;
    const size_t size = read_file(path, &good);
    for (size_t i = 0; i < size; ++i) {
        unsigned char *bad = malloc(size);
        memcpy(bad, good, size);
        bad[i] ^= 0x20;
        write_file(path, bad, size);
        free(bad);
        assert(!load(VS, FS));
        struct stat sb;
        assert(stat(path, &sb) != 0);
    }
    /* Every truncation (and an appended byte) is rejected. */
    for (size_t len = 0; len <= size + 1; ++len) {
        unsigned char *t = malloc(size + 1);
        memcpy(t, good, size);
        t[size] = 0;
        write_file(path, t, len);
        free(t);
        if (len == size) { assert(load(VS, FS)); continue; }
        assert(!load(VS, FS));
    }
    pvz2_shader_cache_take_stats(&st);
    assert(st.rejected == size + size + 1);

    /* The binary check runs on load: a file it rejects is never returned. */
    write_file(path, good, size);
    g_check_reject = 1;
    assert(!load(VS, FS));
    g_check_reject = 0;
    assert(!load(VS, FS));
    /* ...and on store, so a rejected binary is never written. */
    g_check_reject = 1;
    assert(!store(VS, FS));
    g_check_reject = 0;
    assert(!find_entry(path, sizeof path, ".spc", &n) && n == 0);

    /* A different pair whose key names this file is a miss and keeps it. */
    assert(store(VS, FS) && find_entry(path, sizeof path, ".spc", &n));
    const char *other_v = "void main(){gl_Position=vec4(0.0);}";
    configure(0x1111);
    /* Plant VS/FS's file under the other pair's name. */
    {
        Pvz2ShaderCacheEntry tmp;
        unsigned char ovb[333];
        make_bin(ovb, sizeof ovb, 0, 1);
        assert(pvz2_shader_cache_store(other_v, strlen(other_v), FS, strlen(FS), ovb, sizeof ovb, fb, sizeof fb));
        char other[1000];
        DIR *d;
        struct dirent *e;
        char dir[600];
        snprintf(dir, sizeof dir, "%s/%016llx", root, 0x1111ull);
        /* Keep the other pair's file name, VS/FS content. */
        other[0] = 0;
        d = opendir(dir);
        while ((e = readdir(d))) {
            char p[1000];
            snprintf(p, sizeof p, "%s/%s", dir, e->d_name);
            if (e->d_name[0] != '.' && strcmp(p, path)) snprintf(other, sizeof other, "%s", p);
        }
        closedir(d);
        assert(other[0]);
        unsigned char *content;
        size_t cn = read_file(path, &content);
        write_file(other, content, cn);
        free(content);
        assert(!pvz2_shader_cache_load(other_v, strlen(other_v), FS, strlen(FS), &tmp));
        struct stat sb;
        assert(stat(other, &sb) == 0);
        assert(load(VS, FS));
    }

    /* Kill the process at each store step: the next session loads the
     * complete entry or misses and leaves no temporary file behind. */
    const char *steps[] = {"write-half", "tmp-synced", "renamed"};
    for (unsigned s = 0; s < 3; ++s) {
        wipe();
        configure(0x2222);
        pid_t pid = fork();
        if (!pid) {
            g_crash_at = steps[s];
            store(VS, FS);
            _exit(0);
        }
        int status;
        waitpid(pid, &status, 0);
        assert(WIFEXITED(status) && WEXITSTATUS(status) == 42);
        configure(0x2222);
        const int hit = load(VS, FS);
        assert(hit == (s == 2));
        /* A store in the next session cleans the interrupted temporary file. */
        assert(store(VS, FS) && load(VS, FS));
        assert(!find_entry(path, sizeof path, ".tmp", &n) && n == 0);
    }

    /* A new build key ignores old entries and removes their directory. */
    wipe();
    configure(0x3333);
    assert(store(VS, FS));
    configure(0x4444);
    assert(!load(VS, FS));
    assert(count_dirs() == 1);
    assert(store(VS, FS) && count_dirs() == 1 && load(VS, FS));
    configure(0x3333);
    assert(!load(VS, FS));

    /* The file cap stops new entries but keeps loading existing ones. */
    wipe();
    configure(0x5555);
    char vsrc[64];
    for (unsigned i = 0; i < PVZ2_SHADER_CACHE_MAX_FILES; ++i) {
        snprintf(vsrc, sizeof vsrc, "vertex %u", i);
        assert(pvz2_shader_cache_store(vsrc, strlen(vsrc), FS, strlen(FS), vb, sizeof vb, fb, sizeof fb));
    }
    assert(!store(VS, FS));
    configure(0x5555);
    assert(!store(VS, FS));
    snprintf(vsrc, sizeof vsrc, "vertex %u", 7u);
    {
        Pvz2ShaderCacheEntry e;
        assert(pvz2_shader_cache_load(vsrc, strlen(vsrc), FS, strlen(FS), &e));
        pvz2_shader_cache_release(&e);
    }

    /* Oversized inputs are refused without touching the disk. */
    assert(!pvz2_shader_cache_store(VS, PVZ2_SHADER_CACHE_MAX_PART + 1, FS, strlen(FS), vb, sizeof vb, fb, sizeof fb));
    free(good);
    wipe();
    puts("PASS shader cache: exact-pair hits only; every corruption, truncation, crash step, stale key and collision misses safely");
    return 0;
}
