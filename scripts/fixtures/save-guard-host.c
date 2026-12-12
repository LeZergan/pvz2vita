/* Host check for utils/save_guard.c: interrupt every commit path at every
 * step (a killed process), run startup recovery, and require the visible save
 * to be a complete old or new version, never missing or torn. */
#define _GNU_SOURCE
#include "utils/save_guard.h"
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>
#include <dirent.h>

int pvz2_save_guard_recover(void);
static const char *g_crash_at;
void pvz2_save_guard_test_step(const char *step) {
    if (g_crash_at && !strcmp(g_crash_at, step)) _exit(42);
}
static void maybe_crash(const char *step) { pvz2_save_guard_test_step(step); }

static char root[256], save[300], tmp[300];
static char v1[4096], v2[6000];
static size_t v1n, v2n;

static void make_rton(char *buf, size_t *n, size_t len, char fill) {
    memcpy(buf, "RTON\x01\0\0\0", 8);
    memset(buf + 8, fill, len - 12);
    memcpy(buf + len - 4, "DONE", 4);
    *n = len;
}
static void put(const char *path, const char *data, size_t n) {
    FILE *f = fopen(path, "wb"); fwrite(data, 1, n, f); fclose(f);
}
static int get(const char *path, char *buf, size_t cap, size_t *n) {
    FILE *f = fopen(path, "rb"); if (!f) return 0;
    *n = fread(buf, 1, cap, f); fclose(f); return 1;
}
static int stray_files(void) {
    DIR *d = opendir(root); struct dirent *e; int stray = 0;
    while ((e = readdir(d))) if (strstr(e->d_name, ".pvz2vita-")) { printf("  stray %s\n", e->d_name); ++stray; }
    closedir(d); return stray;
}
static void reset(void) {
    char cmd[600]; snprintf(cmd, sizeof cmd, "rm -rf '%s' && mkdir -p '%s'", root, root);
    if (system(cmd)) exit(2);
    put(save, v1, v1n);
}
/* 1 = v1, 2 = v2, 0 = anything else. */
static int state(void) {
    static char buf[8192]; size_t n;
    if (!get(save, buf, sizeof buf, &n)) return 0;
    if (n == v1n && !memcmp(buf, v1, n)) return 1;
    if (n == v2n && !memcmp(buf, v2, n)) return 2;
    return 0;
}

typedef void (*Op)(void);
static void op_truncate_fd(void) {
    int token = pvz2_save_guard_prepare(save, 1, 1);
    int fd = open(save, O_WRONLY | O_CREAT | O_TRUNC, 0666);
    if (fd < 0) { pvz2_save_guard_abort(save, token); _exit(3); }
    pvz2_save_guard_track_fd(fd, save, token);
    pvz2_save_guard_before_write(fd);
    ssize_t w = write(fd, v2, v2n / 2); pvz2_save_guard_note_write(fd, v2n / 2, w);
    maybe_crash("mid-write");
    w = write(fd, v2 + v2n / 2, v2n - v2n / 2); pvz2_save_guard_note_write(fd, v2n - v2n / 2, w);
    int tracked; if (pvz2_save_guard_close(fd, &tracked) || !tracked) _exit(4);
}
static void op_truncate_file(void) {
    int token = pvz2_save_guard_prepare(save, 1, 1);
    FILE *f = fopen(save, "wb");
    if (!f) { pvz2_save_guard_abort(save, token); _exit(3); }
    pvz2_save_guard_track_file(f, save, token);
    fwrite(v2, 1, v2n / 2, f); fflush(f);
    maybe_crash("mid-write");
    fwrite(v2 + v2n / 2, 1, v2n - v2n / 2, f);
    int tracked; if (pvz2_save_guard_fclose(f, &tracked) || !tracked) _exit(4);
}
static void op_truncate_nocreate(void) {
    int token = pvz2_save_guard_prepare(save, 1, 0);
    int fd = open(save, O_WRONLY | O_TRUNC);
    if (fd < 0) { pvz2_save_guard_abort(save, token); _exit(3); }
    pvz2_save_guard_track_fd(fd, save, token);
    pvz2_save_guard_before_write(fd);
    ssize_t w = write(fd, v2, v2n / 2); pvz2_save_guard_note_write(fd, v2n / 2, w);
    maybe_crash("mid-write");
    w = write(fd, v2 + v2n / 2, v2n - v2n / 2); pvz2_save_guard_note_write(fd, v2n - v2n / 2, w);
    int tracked; if (pvz2_save_guard_close(fd, &tracked) || !tracked) _exit(4);
}
static void op_temp_rename(void) {
    int token = pvz2_save_guard_prepare(tmp, 1, 1);
    int fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC, 0666);
    pvz2_save_guard_track_fd(fd, tmp, token);
    ssize_t w = write(fd, v2, v2n / 2); pvz2_save_guard_note_write(fd, v2n / 2, w);
    maybe_crash("mid-write");
    w = write(fd, v2 + v2n / 2, v2n - v2n / 2); pvz2_save_guard_note_write(fd, v2n - v2n / 2, w);
    int tracked; if (pvz2_save_guard_close(fd, &tracked) || !tracked) _exit(4);
    if (pvz2_save_guard_rename(tmp, save)) _exit(5);
}
static void op_in_place(void) {
    /* An "r+" style update: overwrite the start, keep the original tail. */
    int token = pvz2_save_guard_prepare(save, 0, 0);
    int fd = open(save, O_RDWR);
    pvz2_save_guard_track_fd(fd, save, token);
    pvz2_save_guard_before_write(fd);
    ssize_t w = write(fd, v2, 64); pvz2_save_guard_note_write(fd, 64, w);
    maybe_crash("mid-write");
    if (ftruncate(fd, 0) || lseek(fd, 0, SEEK_SET)) _exit(6);
    w = write(fd, v2, v2n); pvz2_save_guard_note_write(fd, v2n, w);
    int tracked; if (pvz2_save_guard_close(fd, &tracked) || !tracked) _exit(4);
}

static int run(const char *name, Op op, const char *crash, int want_done, int want_crashed) {
    reset();
    pid_t pid = fork();
    if (!pid) { g_crash_at = crash; op(); _exit(0); }
    int status; waitpid(pid, &status, 0);
    int code = WIFEXITED(status) ? WEXITSTATUS(status) : -1;
    if (code != 0 && code != 42) { printf("FAIL %s/%s: op exit %d\n", name, crash ? crash : "none", code); return 1; }
    int crashed = code == 42;
    if (!crash && crashed) { printf("FAIL %s: unexpected crash\n", name); return 1; }
    if (crash && !crashed) { printf("FAIL %s/%s: step never reached\n", name, crash); return 1; }
    pvz2_save_guard_recover();
    pvz2_save_guard_recover(); /* idempotent */
    int s = state();
    int want = crashed ? want_crashed : want_done;
    int ok = s != 0 && (want == 0 || s == want) && !stray_files();
    printf("%s %s/%s -> %s\n", ok ? "ok  " : "FAIL", name, crash ? crash : "none",
           s == 1 ? "old" : s == 2 ? "new" : "MISSING/TORN");
    return !ok;
}

static int failure_cases(void) {
    int fails = 0;
    /* Short write: close reports failure, previous save restored, no strays. */
    reset();
    int token = pvz2_save_guard_prepare(save, 1, 1);
    int fd = open(save, O_WRONLY | O_CREAT | O_TRUNC, 0666);
    pvz2_save_guard_track_fd(fd, save, token);
    ssize_t w = write(fd, v2, 10); pvz2_save_guard_note_write(fd, 100, w); /* short */
    int tracked; errno = 0;
    int rc = pvz2_save_guard_close(fd, &tracked);
    int ok = rc == -1 && errno == ENOSPC && state() == 1 && !stray_files();
    printf("%s short write reports ENOSPC and keeps old save\n", ok ? "ok  " : "FAIL"); fails += !ok;

    /* Failed temp write: temp removed, the game's rename cannot commit it. */
    reset();
    token = pvz2_save_guard_prepare(tmp, 1, 1);
    fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC, 0666);
    pvz2_save_guard_track_fd(fd, tmp, token);
    errno = EIO; pvz2_save_guard_note_write(fd, 10, -1);
    rc = pvz2_save_guard_close(fd, &tracked);
    int rename_rc = pvz2_save_guard_rename(tmp, save);
    ok = rc == -1 && rename_rc == -1 && errno == ENOENT && state() == 1 && access(tmp, F_OK) != 0;
    printf("%s failed temp write is never committed\n", ok ? "ok  " : "FAIL"); fails += !ok;

    /* Read-only use of a writable descriptor stages nothing, changes nothing. */
    reset();
    token = pvz2_save_guard_prepare(save, 0, 0);
    fd = open(save, O_RDWR);
    pvz2_save_guard_track_fd(fd, save, token);
    char b[16]; ok = read(fd, b, sizeof b) == (ssize_t)sizeof b;
    rc = pvz2_save_guard_close(fd, &tracked);
    ok = ok && rc == 0 && tracked && state() == 1 && !stray_files();
    printf("%s read-only use of a writable save is untouched\n", ok ? "ok  " : "FAIL"); fails += !ok;

    /* Outside the guarded root: not tracked, plain behaviour. */
    char outside[300], dotted[300];
    snprintf(outside, sizeof outside, "%.*s.outside.dat", (int)strlen(root) - 1, root);
    snprintf(dotted, sizeof dotted, "%s../outside.dat", root);
    ok = !pvz2_save_guard_applies(outside) && !pvz2_save_guard_applies(dotted) &&
         pvz2_save_guard_applies(save) && pvz2_save_guard_rename(save, outside) == -2;
    printf("%s paths outside No_Backup are not guarded\n", ok ? "ok  " : "FAIL"); fails += !ok;

    /* Open failure after staging: original restored. */
    reset();
    token = pvz2_save_guard_prepare(save, 1, 1);
    pvz2_save_guard_abort(save, token);
    ok = state() == 1 && !stray_files();
    printf("%s aborted open restores the staged original\n", ok ? "ok  " : "FAIL"); fails += !ok;

    /* Leftover rename stage with a torn visible file (non-RTON heuristic). */
    reset();
    char old[400]; snprintf(old, sizeof old, "%s.pvz2vita-old", save);
    put(old, v1, v1n); put(save, v2, 100); /* torn RTON: header, no DONE */
    pvz2_save_guard_recover();
    ok = state() == 1;
    printf("%s torn RTON after a rename stage is replaced by the original\n", ok ? "ok  " : "FAIL"); fails += !ok;
    return fails;
}

int main(int argc, char **argv) {
    snprintf(root, sizeof root, "%s/No_Backup/", argc > 1 ? argv[1] : "/tmp/save-guard");
    snprintf(save, sizeof save, "%spp.dat", root);
    snprintf(tmp, sizeof tmp, "%spp.dat.tmp", root);
    pvz2_save_guard_set_root(root);
    make_rton(v1, &v1n, 3000, 'a');
    make_rton(v2, &v2n, 5000, 'b');
    int fails = 0;
    /* Rename-staged replacements keep a synced, complete new file. */
    const char *trunc_steps[] = {"prepare-staged", "mid-write", "close-synced", "commit-before-unlink", NULL};
    for (int i = 0; i < 5; ++i)
        fails += run("truncate-fd", op_truncate_fd, trunc_steps[i], 2, i >= 2 ? 2 : 1);
    const char *file_steps[] = {"prepare-staged", "mid-write", "fclose-synced", "commit-before-unlink", NULL};
    for (int i = 0; i < 5; ++i)
        fails += run("truncate-file", op_truncate_file, file_steps[i], 2, i >= 2 ? 2 : 1);
    /* Copy-staged updates always roll back unless the commit finished. */
    const char *nocreate_steps[] = {"copy-staged", "mid-write", "close-synced", "commit-before-unlink", NULL};
    for (int i = 0; i < 5; ++i)
        fails += run("truncate-nocreate", op_truncate_nocreate, nocreate_steps[i], 2, 1);
    const char *rename_steps[] = {"mid-write", "close-synced", "rename-staged", "rename-committed", NULL};
    for (int i = 0; i < 5; ++i) {
        fails += run("temp-rename", op_temp_rename, rename_steps[i], 2, i == 3 ? 2 : 1);
        char cmd[400]; snprintf(cmd, sizeof cmd, "rm -f '%s'", tmp); if (system(cmd)) return 2;
    }
    const char *inplace_steps[] = {"copy-staged", "mid-write", "close-synced", "commit-before-unlink", NULL};
    for (int i = 0; i < 5; ++i)
        fails += run("in-place", op_in_place, inplace_steps[i], 2, 1);
    fails += failure_cases();
    printf(fails ? "FAIL save guard: %d case(s)\n" : "PASS save guard: every interruption leaves a complete save\n", fails);
    return fails != 0;
}
