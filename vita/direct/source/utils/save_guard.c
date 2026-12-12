/* Crash-safe persistence for the game's save directory. See save_guard.h.
 * Portable POSIX: the host check (scripts/check-save-guard.py) builds this
 * file unchanged and interrupts it at every step of every commit path. */
#include "utils/save_guard.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#ifdef __vita__
#include <psp2/io/stat.h>
#endif

#ifdef PVZ2_SAVE_GUARD_HOST
#include <stdarg.h>
static void sg_log(const char *fmt, ...) {
    va_list ap; va_start(ap, fmt);
    fputs("[SAVE] ", stdout); vprintf(fmt, ap); fputc('\n', stdout);
    va_end(ap);
}
#define SG_LOG(...) sg_log(__VA_ARGS__)
/* Fault injection: the harness may stop the process at numbered steps. */
void pvz2_save_guard_test_step(const char *step);
#define SG_STEP(name) pvz2_save_guard_test_step(name)
#else
#include "utils/telemetry.h"
#define SG_LOG(...) telemetry_log("SAVE", __VA_ARGS__)
#define SG_STEP(name) ((void)0)
#endif

#ifndef DATA_PATH
#define DATA_PATH "ux0:data/pvz2/userdata/"
#endif

#define SG_PATH_MAX 512
#define SG_SLOTS 32
#define SG_COPY_LIMIT (8u * 1024u * 1024u)

/* STAGED: an original is staged. COPIED: by copy (else by rename).
 * LAZY_COPY: copy on the first write. IN_PLACE: the file existed before this
 * open and is updated in place, so a failure must never delete it. */
enum { TOKEN_STAGED = 1, TOKEN_COPIED = 2, TOKEN_LAZY_COPY = 4, TOKEN_IN_PLACE = 8 };

typedef struct {
    int fd;
    FILE *file;
    int token;
    int error;
    char path[SG_PATH_MAX];
} Entry;

static Entry g_entries[SG_SLOTS];
static atomic_int g_live;
static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static char g_root[SG_PATH_MAX] = DATA_PATH "No_Backup/";
static size_t g_root_len = sizeof(DATA_PATH "No_Backup/") - 1;

void pvz2_save_guard_set_root(const char *root) {
    snprintf(g_root, sizeof(g_root), "%s", root);
    g_root_len = strlen(g_root);
}

static int ends_with(const char *s, const char *suffix) {
    size_t n = strlen(s), m = strlen(suffix);
    return n >= m && !memcmp(s + n - m, suffix, m);
}

int pvz2_save_guard_applies(const char *path) {
    if (!path || strncmp(path, g_root, g_root_len) != 0 || !path[g_root_len]) return 0;
    if (strstr(path + g_root_len, "..")) return 0;
    if (ends_with(path, PVZ2_SAVE_GUARD_OLD) || ends_with(path, PVZ2_SAVE_GUARD_COPY) ||
        ends_with(path, PVZ2_SAVE_GUARD_BAD)) return 0;
    return strlen(path) + sizeof(PVZ2_SAVE_GUARD_BAD) < SG_PATH_MAX;
}

static int copy_synced(const char *src, const char *dst);
static void stage_name(char *out, const char *path, const char *suffix) {
    snprintf(out, SG_PATH_MAX, "%s%s", path, suffix);
}
static void stage_for(char *out, const char *path, int token) {
    stage_name(out, path, (token & TOKEN_COPIED) ? PVZ2_SAVE_GUARD_COPY : PVZ2_SAVE_GUARD_OLD);
}
/* Copy-stage the current contents. Returns the resulting token bits. */
static int stage_copy(const char *path) {
    char copy[SG_PATH_MAX];
    stage_name(copy, path, PVZ2_SAVE_GUARD_COPY);
    unlink(copy);
    if (!copy_synced(path, copy)) return 0;
    SG_STEP("copy-staged");
    return TOKEN_STAGED | TOKEN_COPIED;
}

static int file_size(const char *path, off_t *size) {
    struct stat st;
    if (stat(path, &st) != 0 || !S_ISREG(st.st_mode)) return 0;
    if (size) *size = st.st_size;
    return 1;
}

/* Synced byte copy for in-place updates (bounded: saves are small). */
static int copy_synced(const char *src, const char *dst) {
    off_t size = 0;
    if (!file_size(src, &size) || (unsigned long long)size > SG_COPY_LIMIT) return 0;
    int in = open(src, O_RDONLY);
    if (in < 0) return 0;
    int out = open(dst, O_WRONLY | O_CREAT | O_TRUNC, 0666);
    if (out < 0) { close(in); return 0; }
    char buf[16384];
    int ok = 1;
    for (;;) {
        ssize_t n = read(in, buf, sizeof(buf));
        if (n < 0) { ok = 0; break; }
        if (!n) break;
        for (ssize_t done = 0; done < n;) {
            ssize_t w = write(out, buf + done, (size_t)(n - done));
            if (w <= 0) { ok = 0; break; }
            done += w;
        }
        if (!ok) break;
    }
    if (ok && fsync(out) != 0) ok = 0;
    if (close(out) != 0) ok = 0;
    close(in);
    if (!ok) unlink(dst);
    return ok;
}

int pvz2_save_guard_prepare(const char *path, int truncating, int creating) {
    off_t size = 0;
    if (!pvz2_save_guard_applies(path) || !file_size(path, &size) || size <= 0) return 0;
    if (truncating && creating) {
        /* A stage left by an earlier failed cleanup is older than the
         * current file; replace it. The rename itself is atomic. */
        char old[SG_PATH_MAX];
        stage_name(old, path, PVZ2_SAVE_GUARD_OLD);
        unlink(old);
        if (rename(path, old) == 0) { SG_STEP("prepare-staged"); return TOKEN_STAGED; }
        return 0;
    }
    /* Truncate without create would fail on a moved file: copy instead. */
    if (truncating) return TOKEN_IN_PLACE | stage_copy(path);
    /* In-place update: copy on the first actual write (many writable opens
     * only read). Callers of buffered FILE streams copy immediately. */
    return TOKEN_IN_PLACE | TOKEN_LAZY_COPY;
}

void pvz2_save_guard_abort(const char *path, int token) {
    if (!(token & TOKEN_STAGED)) return;
    char old[SG_PATH_MAX];
    stage_for(old, path, token);
    if (token & TOKEN_COPIED) { unlink(old); return; }
    if (!file_size(path, NULL)) rename(old, path);
}

static void track(int fd, FILE *file, const char *path, int token) {
    pthread_mutex_lock(&g_lock);
    for (unsigned i = 0; i < SG_SLOTS; ++i) {
        Entry *e = &g_entries[i];
        if (e->fd >= 0 || e->file) continue;
        e->fd = fd;
        e->file = file;
        e->token = token;
        e->error = 0;
        snprintf(e->path, sizeof(e->path), "%s", path);
        atomic_fetch_add(&g_live, 1);
        pthread_mutex_unlock(&g_lock);
        return;
    }
    pthread_mutex_unlock(&g_lock);
    /* Untracked (unrealistic: 32 open saves). Any stage stays for startup
     * recovery, which validates the visible file against it. */
    SG_LOG("guard table full; %s is not tracked", path);
}

static pthread_once_t g_entries_once = PTHREAD_ONCE_INIT;
static void entries_reset(void) {
    for (unsigned i = 0; i < SG_SLOTS; ++i) g_entries[i].fd = -1;
}
static void entries_init(void) { pthread_once(&g_entries_once, entries_reset); }

void pvz2_save_guard_track_fd(int fd, const char *path, int token) {
    if (fd < 0 || !pvz2_save_guard_applies(path)) return;
    entries_init();
    track(fd, NULL, path, token);
}

void pvz2_save_guard_track_file(FILE *file, const char *path, int token) {
    if (!file || !pvz2_save_guard_applies(path)) return;
    entries_init();
    /* Buffered writes bypass the loader; stage before the first one. */
    if (token & TOKEN_LAZY_COPY) token = (token & TOKEN_IN_PLACE) | stage_copy(path);
    track(-1, file, path, token);
}

/* Returns a slot index with the lock held, or -1 (lock released). */
static int find_locked(int fd, FILE *file) {
    if (!atomic_load(&g_live)) return -1;
    pthread_mutex_lock(&g_lock);
    for (int i = 0; i < SG_SLOTS; ++i) {
        Entry *e = &g_entries[i];
        if ((file && e->file == file) || (!file && fd >= 0 && e->fd == fd)) return i;
    }
    pthread_mutex_unlock(&g_lock);
    return -1;
}

void pvz2_save_guard_before_write(int fd) {
    int i = find_locked(fd, NULL);
    if (i < 0) return;
    Entry *e = &g_entries[i];
    if (!(e->token & TOKEN_LAZY_COPY)) { pthread_mutex_unlock(&g_lock); return; }
    char path[SG_PATH_MAX];
    snprintf(path, sizeof(path), "%s", e->path);
    e->token &= ~TOKEN_LAZY_COPY;
    pthread_mutex_unlock(&g_lock);
    int staged = stage_copy(path);
    i = find_locked(fd, NULL);
    if (i < 0) return;
    g_entries[i].token |= staged;
    pthread_mutex_unlock(&g_lock);
}

static void note_error(int fd, int error) {
    int i = find_locked(fd, NULL);
    if (i < 0) return;
    if (!g_entries[i].error) g_entries[i].error = error ? error : EIO;
    pthread_mutex_unlock(&g_lock);
}

void pvz2_save_guard_note_write(int fd, size_t requested, ssize_t written) {
    if (written >= 0 && (size_t)written == requested) return;
    note_error(fd, written < 0 ? errno : ENOSPC);
}

void pvz2_save_guard_note_result(int fd, int result) {
    if (result != 0) note_error(fd, errno);
}

static int take(int fd, FILE *file, Entry *out) {
    int i = find_locked(fd, file);
    if (i < 0) return 0;
    *out = g_entries[i];
    g_entries[i].fd = -1;
    g_entries[i].file = NULL;
    atomic_fetch_sub(&g_live, 1);
    pthread_mutex_unlock(&g_lock);
    return 1;
}

/* Commit or roll back after the descriptor was synced and closed. */
static int finish(const Entry *e, int error) {
    char old[SG_PATH_MAX];
    stage_for(old, e->path, e->token);
    if (!error) {
        SG_STEP("commit-before-unlink");
        if (e->token & TOKEN_STAGED) unlink(old);
        return 0;
    }
    if (e->token & TOKEN_STAGED) {
        /* Never delete the visible file before its replacement exists. */
        char bad[SG_PATH_MAX];
        stage_name(bad, e->path, PVZ2_SAVE_GUARD_BAD);
        unlink(bad);
        if (rename(e->path, bad) == 0 || !file_size(e->path, NULL)) {
            if (rename(old, e->path) == 0) unlink(bad);
        }
    } else if (!(e->token & TOKEN_IN_PLACE)) {
        /* A new file that failed (for example a temporary copy) must not
         * be committed later by the game's own rename. */
        unlink(e->path);
    }
    SG_LOG("write of %s failed (errno %d); previous save kept", e->path, error);
    errno = error;
    return -1;
}

int pvz2_save_guard_close(int fd, int *tracked) {
    Entry e;
    *tracked = 0;
    if (fd < 0 || !take(fd, NULL, &e)) return 0;
    *tracked = 1;
    int error = e.error;
    if (fsync(fd) != 0 && !error) error = errno ? errno : EIO;
    SG_STEP("close-synced");
    if (close(fd) != 0 && !error) error = errno ? errno : EIO;
    return finish(&e, error);
}

int pvz2_save_guard_fclose(FILE *file, int *tracked) {
    Entry e;
    *tracked = 0;
    if (!file || !atomic_load(&g_live)) return 0;
    if (!take(-1, file, &e) && !take(fileno(file), NULL, &e)) return 0;
    *tracked = 1;
    int error = ferror(file) ? EIO : 0;
    if (fflush(file) != 0 && !error) error = errno ? errno : EIO;
    if (fsync(fileno(file)) != 0 && !error) error = errno ? errno : EIO;
    SG_STEP("fclose-synced");
    if (fclose(file) != 0 && !error) error = errno ? errno : EIO;
    return finish(&e, error) ? EOF : 0;
}

int pvz2_save_guard_rename(const char *src, const char *dst) {
    if (!pvz2_save_guard_applies(dst) || !file_size(dst, NULL)) return -2;
    if (!file_size(src, NULL)) { errno = ENOENT; return -1; }
    char old[SG_PATH_MAX];
    stage_name(old, dst, PVZ2_SAVE_GUARD_OLD);
    unlink(old);
    if (rename(dst, old) != 0) return -2;
    SG_STEP("rename-staged");
    if (rename(src, dst) != 0) {
        int error = errno;
        rename(old, dst);
        errno = error;
        return -1;
    }
    SG_STEP("rename-committed");
    unlink(old);
    return 0;
}

/* ---- startup recovery ---- */

static int read_at(const char *path, off_t offset, char *buf, size_t n) {
    int fd = open(path, O_RDONLY);
    if (fd < 0) return 0;
    int ok = lseek(fd, offset, SEEK_SET) == offset && read(fd, buf, n) == (ssize_t)n;
    close(fd);
    return ok;
}

/* Is the visible file a finished write? Staged originals are complete. */
static int looks_complete(const char *path, const char *old) {
    off_t size = 0, old_size = 0;
    if (!file_size(path, &size) || size <= 0) return 0;
    file_size(old, &old_size);
    char head[4];
    if (old_size >= 8 && read_at(old, 0, head, 4) && !memcmp(head, "RTON", 4)) {
        char tail[4];
        return size >= 8 && read_at(path, 0, head, 4) && !memcmp(head, "RTON", 4) &&
               read_at(path, size - 4, tail, 4) && !memcmp(tail, "DONE", 4);
    }
    /* Unknown format: a partial write is shorter than the original. */
    return size >= old_size / 2;
}

static int recover_one(const char *old, int copied) {
    char path[SG_PATH_MAX];
    size_t n = strlen(old) - (copied ? sizeof(PVZ2_SAVE_GUARD_COPY) : sizeof(PVZ2_SAVE_GUARD_OLD)) + 1;
    memcpy(path, old, n);
    path[n] = 0;
    if (!file_size(path, NULL)) {
        if (rename(old, path) == 0) { SG_LOG("restored %s from its staged original", path); return 1; }
        return 0;
    }
    /* An in-place update can be torn anywhere: only a finished commit
     * removes its copy, so a surviving copy is always the consistent one. */
    if (!copied && looks_complete(path, old)) { unlink(old); return 0; }
    char bad[SG_PATH_MAX];
    stage_name(bad, path, PVZ2_SAVE_GUARD_BAD);
    unlink(bad);
    if (rename(path, bad) == 0 && rename(old, path) == 0) {
        unlink(bad);
        SG_LOG("interrupted write of %s rolled back to its staged original", path);
        return 1;
    }
    return 0;
}

static int recover_dir(const char *dir, unsigned depth) {
    if (depth > 4) return 0;
    DIR *d = opendir(dir);
    if (!d) return 0;
    /* Collect first: renaming while iterating is unspecified. */
    char (*names)[256] = malloc(128 * sizeof(*names));
    unsigned char *is_dir = malloc(128);
    unsigned count = 0;
    struct dirent *ent;
    while (names && is_dir && count < 128 && (ent = readdir(d))) {
        if (!strcmp(ent->d_name, ".") || !strcmp(ent->d_name, "..")) continue;
        const int staged = ends_with(ent->d_name, PVZ2_SAVE_GUARD_OLD) ||
                           ends_with(ent->d_name, PVZ2_SAVE_GUARD_COPY);
#ifdef __vita__
        /* Vita directory entries carry their stat: no per-file lookup. */
        const int dir_entry = SCE_S_ISDIR(ent->d_stat.st_mode);
#else
        char full[SG_PATH_MAX];
        struct stat st;
        if ((size_t)snprintf(full, sizeof(full), "%s%s", dir, ent->d_name) >= sizeof(full) ||
            stat(full, &st) != 0) continue;
        const int dir_entry = S_ISDIR(st.st_mode);
#endif
        if ((dir_entry || staged) && strlen(dir) + strlen(ent->d_name) + 2 < SG_PATH_MAX) {
            snprintf(names[count], sizeof(names[count]), "%s", ent->d_name);
            is_dir[count++] = dir_entry != 0;
        }
    }
    closedir(d);
    int restored = 0;
    for (unsigned i = 0; i < count; ++i) {
        char full[SG_PATH_MAX];
        snprintf(full, sizeof(full), "%s%s%s", dir, names[i], is_dir[i] ? "/" : "");
        restored += is_dir[i] ? recover_dir(full, depth + 1)
                              : recover_one(full, ends_with(full, PVZ2_SAVE_GUARD_COPY));
    }
    free(names);
    free(is_dir);
    return restored;
}

int pvz2_save_guard_recover(void) {
    entries_init();
    return recover_dir(g_root, 0);
}
