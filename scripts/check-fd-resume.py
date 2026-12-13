"""Standby-proof read handles (fd_resume.c) and log reopening (bounded_log.h).

Builds the production file against a mock of newlib's Vita descriptor table
and a mock kernel whose "standby" invalidates every open handle, as the Vita
does for homebrew without the FdFix plugin. No device, SDK or game data.
"""
from pathlib import Path
import shutil, subprocess, tempfile

ROOT = Path(__file__).resolve().parents[1]
SOURCE = ROOT / 'vita/direct/source'
work = Path(tempfile.mkdtemp(prefix='fd-resume-'))
stub = work / 'stub'
stub.mkdir()
(stub / 'reent.h').write_text(r'''
#ifndef STUB_REENT_H
#define STUB_REENT_H
#include <sys/types.h>
struct _reent { int _errno; };
typedef ssize_t _ssize_t;
typedef off_t _off_t;
#endif
''')
(stub / 'fd_resume_host.h').write_text(r'''
#ifndef STUB_FD_RESUME_HOST_H
#define STUB_FD_RESUME_HOST_H
#include <stdio.h>
typedef int SceUID;
typedef struct { int unused[8]; } SceKernelLwMutexWork;
#define SCE_O_RDONLY 1
#define SCE_SEEK_SET 0
int sceKernelLockLwMutex(SceKernelLwMutexWork *, int, unsigned int *);
int sceKernelUnlockLwMutex(SceKernelLwMutexWork *, int);
SceUID sceIoOpen(const char *, int, int);
long sceIoLseek32(SceUID, long, int);
int sceIoClose(SceUID);
#define FD_LOG(...) (printf("[IO] " __VA_ARGS__), putchar('\n'))
/* Mock kernel and newlib (mock.c), separate objects as in the real link. */
#define FILES 8
typedef struct { char path[64]; unsigned size; int exists; } File;
extern File files[FILES];
extern atomic_int kernel_opens, kernel_closes, fail_opens, wrong_flags_once, standbys;
/* Kernel calls made with a handle after it was closed: the bug the
 * phase/graveyard scheme exists to prevent. Must stay 0. */
extern atomic_int stale_uses;
unsigned char byte_at(int file, unsigned offset);
void add_file(int i, const char *path, unsigned size);
void standby(void);
int live_handles(void);
int close_fd(int fd);
int dup_fd(int fd);
void mock_init(void);
/* Runs once inside the next newlib read, before it loads the handle. */
extern void (*inject_in_read)(void *entry);
void kill_handle(int uid);
int entry_uid(void *entry);
void set_entry_uid(void *entry, int uid);
#endif
''')

harness = work / 'harness.c'
harness.write_text(r'''
#define _GNU_SOURCE
#include <assert.h>
#include <unistd.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <reent.h>
#include "fd_resume_host.h"
#include "utils/fd_resume.h"

#define PVZ2_FD_RESUME_HOST 1
#include "utils/fd_resume.c"

/* ---- callers, as newlib's read/lseek/fopen and the port use them ---- */
static __thread struct _reent reent;
static int xopen(const char *p, int flags) { return __wrap__open_r(&reent, p, flags, 0666); }
static ssize_t xread(int fd, void *b, size_t n) { return __wrap__read_r(&reent, fd, b, n); }
static off_t xseek(int fd, off_t o, int w) { return __wrap__lseek_r(&reent, fd, o, w); }
static void expect_bytes(int file, unsigned at, const unsigned char *b, size_t n) {
    for (size_t i = 0; i < n; ++i) assert(b[i] == byte_at(file, at + (unsigned)i));
}

static void basics(void) {
    unsigned char b[4096];
    int fd = xopen("ux0:data/pvz2/main.obb", O_RDONLY);
    assert(fd >= 3);
    int opens = atomic_load(&kernel_opens);
    /* Normal use never reopens anything. */
    for (int i = 0; i < 50; ++i) { assert(xread(fd, b, 100) == 100); expect_bytes(0, 100u * i, b, 100); }
    assert(xseek(fd, 0, SEEK_CUR) == 5000 && atomic_load(&kernel_opens) == opens && pvz2_fd_resume_reopened() == 0);

    standby();   /* stdio-style sequential read continues where it was */
    assert(xread(fd, b, 300) == 300); expect_bytes(0, 5000, b, 300);
    assert(pvz2_fd_resume_reopened() == 1 && atomic_load(&kernel_opens) == opens + 1);
    assert(xseek(fd, 0, SEEK_CUR) == 5300);

    standby();   /* ftell-style query reports the tracked position */
    assert(xseek(fd, 0, SEEK_CUR) == 5300 && pvz2_fd_resume_reopened() == 2);
    standby();   /* relative and absolute seeks */
    assert(xseek(fd, 700, SEEK_CUR) == 6000 && pvz2_fd_resume_reopened() == 3);
    assert(xread(fd, b, 10) == 10); expect_bytes(0, 6000, b, 10);
    standby();
    assert(xseek(fd, -16, SEEK_END) == 60000 - 16);
    assert(xread(fd, b, 100) == 16); expect_bytes(0, 60000 - 16, b, 16);
    assert(xread(fd, b, 100) == 0);

    standby();   /* positioned reads leave the sequential position alone */
    assert(__wrap_pread(fd, b, 64, 12345) == 64); expect_bytes(0, 12345, b, 64);
    assert(xseek(fd, 0, SEEK_CUR) == 60000);
    standby();
    struct stat st;
    assert(__wrap__fstat_r(&reent, fd, &st) == 0 && st.st_size == 60000);

    /* Argument errors are reported without touching storage. */
    opens = atomic_load(&kernel_opens);
    assert(xseek(fd, -1, SEEK_SET) == -1 && reent._errno == EINVAL);
    assert(__wrap_pread(fd, b, 4, -5) == -1 && errno == EINVAL);
    assert(atomic_load(&kernel_opens) == opens);

    /* dup shares one kernel handle and position. */
    int copy = dup_fd(fd);
    assert(xseek(fd, 100, SEEK_SET) == 100);
    standby();
    unsigned before = pvz2_fd_resume_reopened();
    assert(xread(copy, b, 50) == 50); expect_bytes(0, 100, b, 50);
    assert(xread(fd, b, 50) == 50); expect_bytes(0, 150, b, 50);
    assert(pvz2_fd_resume_reopened() == before + 1);
    close_fd(copy); close_fd(fd);
    assert(live_handles() == 0);
}

/* Another thread reopens this descriptor, but a second standby kills its new
 * handle before it is swapped in. This call must not stop at that handle. */
static void install_dead_reopen(void *entry) {
    const int old = entry_uid(entry);
    standby();
    const int other = sceIoOpen(files[0].path, SCE_O_RDONLY, 0);
    assert(other > 0);
    kill_handle(other);
    set_entry_uid(entry, other);
    sceIoClose(old);   /* that thread's own clean-up of the handle it replaced */
}
static void straddled_reopen(void) {
    unsigned char b[64];
    int fd = xopen(files[0].path, O_RDONLY);
    assert(xread(fd, b, 40) == 40);
    for (int pass = 0; pass < 2; ++pass) {
        const unsigned reopened = pvz2_fd_resume_reopened();
        inject_in_read = install_dead_reopen;
        if (pass == 0) { assert(xread(fd, b, 16) == 16); expect_bytes(0, 40, b, 16); }
        else { assert(__wrap_pread(fd, b, 16, 900) == 16); expect_bytes(0, 900, b, 16); }
        assert(!inject_in_read && pvz2_fd_resume_reopened() == reopened + 1);
    }
    close_fd(fd);
    assert(live_handles() == 0);
}

static void refusals(void) {
    unsigned char b[64];
    /* Writable descriptors are never reopened (saves report the failure). */
    for (int mode = 0; mode < 2; ++mode) {
        int fd = xopen("ux0:data/pvz2/userdata/No_Backup/pp.dat", mode ? O_RDWR : O_WRONLY);
        assert(fd >= 3);
        standby();
        int opens = atomic_load(&kernel_opens);
        assert(xread(fd, b, 8) == -1 && reent._errno == EBADF);
        assert(xseek(fd, 0, SEEK_CUR) == -1 && __wrap_pread(fd, b, 8, 0) == -1);
        assert(atomic_load(&kernel_opens) == opens);
        close_fd(fd);
    }
    /* Directories are not files. */
    int dir = xopen("ux0:data/pvz2/userdata/No_Backup/pp.dat", O_RDONLY | O_DIRECTORY);
    standby();
    int opens = atomic_load(&kernel_opens);
    assert(xread(dir, b, 8) == -1 && atomic_load(&kernel_opens) == opens);
    close_fd(dir);
    /* A file that cannot be reopened keeps failing, with nothing leaked. */
    int fd = xopen("ux0:data/pvz2/cache/a.bin", O_RDONLY);
    assert(xread(fd, b, 20) == 20);
    standby();
    files[2].exists = 0;
    unsigned failed = pvz2_fd_resume_failed(), reopened = pvz2_fd_resume_reopened();
    assert(xread(fd, b, 8) == -1 && reent._errno == EBADF);
    assert(pvz2_fd_resume_failed() == failed + 1 && pvz2_fd_resume_reopened() == reopened);
    files[2].exists = 1;   /* card back: the next call recovers at the old position */
    assert(xread(fd, b, 8) == 8); expect_bytes(2, 20, b, 8);
    atomic_store(&fail_opens, 1);
    standby();
    assert(xread(fd, b, 8) == -1);
    atomic_store(&fail_opens, 0);
    close_fd(fd);
    assert(live_handles() == 0);
    /* Unknown descriptors are left to newlib. */
    assert(xread(200, b, 8) == -1 && reent._errno == EBADF);
}

/* Sequential readers on their own files, positioned readers sharing one, and a
 * thread that keeps putting the "console" to sleep. */
static atomic_int stop;
static int shared_fd;
static void *sequential(void *arg) {
    const int file = (int)(intptr_t)arg;
    unsigned char b[512];
    for (int round = 0; round < 40; ++round) {
        int fd = xopen(files[file].path, O_RDONLY);
        assert(fd >= 3);
        unsigned at = 0;
        for (;;) {
            const int slept = atomic_load(&standbys);
            ssize_t n = xread(fd, b, 1 + (at * 13u) % 500u);
            /* One retry covers one standby; failing needs a second one that
             * landed between the reopen and the retry. */
            if (n < 0) { assert(atomic_load(&standbys) - slept >= 1); continue; }
            if (!n) break;
            expect_bytes(file, at, b, (size_t)n);
            at += (unsigned)n;
            if (at % 7u == 3u) {
                const int before = atomic_load(&standbys);
                const off_t where = xseek(fd, 0, SEEK_CUR);
                assert(where == (off_t)at || (where < 0 && atomic_load(&standbys) - before >= 1));
            }
        }
        assert(at == files[file].size);
        close_fd(fd);
    }
    return NULL;
}
static void *positioned(void *arg) {
    unsigned seed = (unsigned)(intptr_t)arg;
    unsigned char b[256];
    for (int i = 0; i < 4000; ++i) {
        seed = seed * 1103515245u + 12345u;
        unsigned at = (seed >> 8) % (60000u - 256u);
        const int slept = atomic_load(&standbys);
        const ssize_t n = __wrap_pread(shared_fd, b, 256, at);
        if (n < 0) { assert(atomic_load(&standbys) - slept >= 1); continue; }
        assert(n == 256);
        expect_bytes(0, at, b, 256);
    }
    return NULL;
}
static int sleep_gap_us;
static void *sleeper(void *arg) {
    (void)arg;
    while (!atomic_load(&stop)) {
        standby();
        if (sleep_gap_us) usleep((useconds_t)sleep_gap_us);
        else for (volatile int i = 0; i < 20000; ++i) {}
    }
    return NULL;
}
/* gap 0: handles die every few microseconds, faster than calls finish; data
 * must stay right and every replaced handle is closed or counted. Otherwise
 * (still far more often than a console can sleep) nothing may be left open. */
static void concurrency(int gap_us) {
    const unsigned reopened = pvz2_fd_resume_reopened();
    const int slept = atomic_load(&standbys);
    sleep_gap_us = gap_us;
    atomic_store(&stop, 0);
    shared_fd = xopen(files[0].path, O_RDONLY);
    pthread_t s, t[7];
    pthread_create(&s, NULL, sleeper, NULL);
    for (int i = 0; i < 4; ++i) pthread_create(&t[i], NULL, sequential, (void *)(intptr_t)(3 + i));
    for (int i = 4; i < 7; ++i) pthread_create(&t[i], NULL, positioned, (void *)(intptr_t)(i * 77 + gap_us));
    for (int i = 0; i < 7; ++i) pthread_join(t[i], NULL);
    atomic_store(&stop, 1); pthread_join(s, NULL);
    close_fd(shared_fd);
    unsigned parked = 0;
    for (int i = 0; i < FD_GRAVES; ++i) parked += g_grave[i].uid > 0;
    assert(parked == g_graves);
    for (int i = 0; i < 256; ++i) assert(!g_busy[i][0] && !g_busy[i][1] && !g_dead[i][0] && !g_dead[i][1]);
    printf("gap %dus: %d standbys, %u reopens, %u parked, %u left open\n", gap_us,
           atomic_load(&standbys) - slept, pvz2_fd_resume_reopened() - reopened, g_graves, g_leaked);
    assert((unsigned)live_handles() == g_leaked + g_graves);
    assert(pvz2_fd_resume_reopened() - reopened > 20);
    if (gap_us) assert(g_leaked == 0 && g_graves == 0 && live_handles() == 0);
}

static void layout_guard(void) {
    unsigned char b[16];
    atomic_store(&wrong_flags_once, 1);
    int odd = xopen(files[0].path, O_RDONLY);   /* table disagrees with the call */
    close_fd(odd);
    int fd = xopen(files[0].path, O_RDONLY);
    standby();
    unsigned reopened = pvz2_fd_resume_reopened();
    assert(xread(fd, b, 8) == -1 && pvz2_fd_resume_reopened() == reopened);
    close_fd(fd);
}

int main(int argc, char **argv) {
    mock_init();
    add_file(0, "ux0:data/pvz2/main.obb", 60000);
    add_file(1, "ux0:data/pvz2/userdata/No_Backup/pp.dat", 4000);
    add_file(2, "ux0:data/pvz2/cache/a.bin", 3000);
    for (int i = 3; i < 7; ++i) { char p[64]; snprintf(p, sizeof(p), "ux0:data/pvz2/cache/%d.bin", i); add_file(i, p, 5000u + 977u * i); }
    const int mode = argc > 1 ? atoi(argv[1]) : 0;
    if (mode == 0) { basics(); straddled_reopen(); refusals(); concurrency(1000); }
    else if (mode == 2) concurrency(0);
    else layout_guard();
    assert(atomic_load(&stale_uses) == 0);
    puts("PASS");
    return 0;
}
''')
mock_c = work / 'mock.c'
mock_c.write_text(r'''
#define _GNU_SOURCE
#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <reent.h>
#include "fd_resume_host.h"
#include "utils/fd_resume.h"

/* ---- mock kernel: files, handles, standby ---- */
#define HANDLES 4096
#define SCE_EBADF ((int)0x80010009)
/* 0 free, 1 live, 2 dead. A uid carries its slot's generation, so a uid used
 * after its close is recognised even once the slot is reused. */
typedef struct { int state; int file; long pos; unsigned gen; } Handle;
File files[FILES];
static Handle handles[HANDLES];
static pthread_mutex_t kernel = PTHREAD_MUTEX_INITIALIZER;
atomic_int kernel_opens, kernel_closes, fail_opens, standbys, stale_uses;
unsigned char byte_at(int file, unsigned offset) { return (unsigned char)(offset * 7u + file * 31u + (offset >> 8)); }
static int file_named(const char *path) {
    for (int i = 0; i < FILES; ++i) if (files[i].exists && !strcmp(files[i].path, path)) return i;
    return -1;
}
void add_file(int i, const char *path, unsigned size) {
    snprintf(files[i].path, sizeof(files[i].path), "%s", path); files[i].size = size; files[i].exists = 1;
}
void standby(void) {
    pthread_mutex_lock(&kernel);
    for (int i = 0; i < HANDLES; ++i) if (handles[i].state == 1) handles[i].state = 2;
    atomic_fetch_add(&standbys, 1);   /* counted once every handle is dead */
    pthread_mutex_unlock(&kernel);
}
int live_handles(void) {
    int n = 0;
    pthread_mutex_lock(&kernel);
    for (int i = 0; i < HANDLES; ++i) n += handles[i].state != 0;
    pthread_mutex_unlock(&kernel);
    return n;
}
#define UID(i, gen) (0x40000000 | (int)(((gen) & 0x3fffu) << 12) | (i))
/* Under the kernel lock. NULL for a uid never issued or already closed. */
static Handle *handle(int uid) {
    if ((uid & 0xc0000000) != 0x40000000) return NULL;
    Handle *h = &handles[uid & (HANDLES - 1)];
    if (!h->state || UID(uid & (HANDLES - 1), h->gen) != uid) {
        atomic_fetch_add(&stale_uses, 1);
        return NULL;
    }
    return h;
}
SceUID sceIoOpen(const char *path, int flags, int mode) {
    (void)mode;
    atomic_fetch_add(&kernel_opens, 1);
    if (atomic_load(&fail_opens)) return (int)0x80010002;
    pthread_mutex_lock(&kernel);
    int f = file_named(path), uid = (int)0x80010002;
    if (f >= 0) for (int i = 0; i < HANDLES; ++i) if (!handles[i].state) {
        handles[i] = (Handle){1, f, 0, handles[i].gen + 1}; uid = UID(i, handles[i].gen); break;
    }
    pthread_mutex_unlock(&kernel);
    assert(flags == SCE_O_RDONLY || flags == 0x0602 || flags == 2);
    return uid;
}
int sceIoClose(SceUID uid) {
    pthread_mutex_lock(&kernel);
    Handle *h = handle(uid);
    assert(h && h->state);   /* never a double or foreign close */
    h->state = 0;
    pthread_mutex_unlock(&kernel);
    atomic_fetch_add(&kernel_closes, 1);
    return 0;
}
long sceIoLseek32(SceUID uid, long offset, int whence) {
    pthread_mutex_lock(&kernel);
    Handle *h = handle(uid);
    long r;
    if (!h || h->state != 1) r = SCE_EBADF;
    else {
        long base = whence == 0 ? 0 : whence == 1 ? h->pos : (long)files[h->file].size;
        r = base + offset < 0 ? (long)(int)0x80010016 : (h->pos = base + offset);
    }
    pthread_mutex_unlock(&kernel);
    return r;
}
static int kernel_read(int uid, void *buf, size_t n, long at, int positioned) {
    pthread_mutex_lock(&kernel);
    Handle *h = handle(uid);
    int r;
    if (!h || h->state != 1) r = SCE_EBADF;
    else {
        long pos = positioned ? at : h->pos, size = files[h->file].size;
        r = pos >= size ? 0 : (int)((long)n < size - pos ? (long)n : size - pos);
        for (int i = 0; i < r; ++i) ((unsigned char *)buf)[i] = byte_at(h->file, (unsigned)(pos + i));
        if (!positioned) h->pos += r;
    }
    pthread_mutex_unlock(&kernel);
    return r;
}

/* ---- mock newlib (libc/sys/vita), same table layout and locking ---- */
typedef struct { int sce_uid; uint8_t type; uint8_t pad[3]; int ref_count; char *filename; int flags; } Desc;
Desc *__vita_fdmap[256];
Desc __vita_fdmap_pool[256];
SceKernelLwMutexWork _newlib_fd_mutex;
static pthread_mutex_t fd_lock;
static __thread int lock_depth;
atomic_int wrong_flags_once;
int sceKernelLockLwMutex(SceKernelLwMutexWork *w, int n, unsigned int *t) {
    (void)t; assert(w == &_newlib_fd_mutex && n == 1); pthread_mutex_lock(&fd_lock); ++lock_depth; return 0;
}
int sceKernelUnlockLwMutex(SceKernelLwMutexWork *w, int n) {
    assert(w == &_newlib_fd_mutex && n == 1 && lock_depth > 0); --lock_depth; pthread_mutex_unlock(&fd_lock); return 0;
}
static Desc *grab(int fd) {
    sceKernelLockLwMutex(&_newlib_fd_mutex, 1, NULL);
    Desc *m = fd > 0 && fd < 256 ? __vita_fdmap[fd] : NULL;
    if (m) ++m->ref_count;
    sceKernelUnlockLwMutex(&_newlib_fd_mutex, 1);
    return m;
}
static void drop(Desc *m) {
    sceKernelLockLwMutex(&_newlib_fd_mutex, 1, NULL);
    if (--m->ref_count == 0) {
        sceIoClose(m->sce_uid);
        free(m->filename); memset(m, 0, sizeof(*m));
    }
    sceKernelUnlockLwMutex(&_newlib_fd_mutex, 1);
}
static int to_errno(int sce) { return sce == SCE_EBADF ? EBADF : sce == (int)0x80010016 ? EINVAL : ENOENT; }
int __real__open_r(struct _reent *r, const char *file, int flags, int mode) {
    (void)mode;
    const int directory = (flags & O_DIRECTORY) != 0;
    int uid = sceIoOpen(file, (flags & O_ACCMODE) == O_RDONLY ? SCE_O_RDONLY : (flags & O_ACCMODE) == O_RDWR ? 0x0602 : 2, 0666);
    if (uid < 0) { r->_errno = to_errno(uid); return -1; }
    sceKernelLockLwMutex(&_newlib_fd_mutex, 1, NULL);
    int fd = -1;
    for (int i = 3; i < 256 && fd < 0; ++i) if (!__vita_fdmap[i])
        for (int p = 0; p < 256; ++p) if (!__vita_fdmap_pool[p].ref_count) {
            __vita_fdmap[i] = &__vita_fdmap_pool[p]; __vita_fdmap[i]->ref_count = 1; fd = i; break;
        }
    assert(fd >= 0);
    Desc *m = __vita_fdmap[fd];
    m->sce_uid = uid; m->type = directory ? 1 : 0; m->filename = strdup(file);
    m->flags = atomic_exchange(&wrong_flags_once, 0) ? flags ^ 0x400 : flags;
    sceKernelUnlockLwMutex(&_newlib_fd_mutex, 1);
    r->_errno = 0;
    return fd;
}
_ssize_t __real__read_r(struct _reent *r, int fd, void *buf, size_t n) {
    Desc *m = grab(fd);
    if (!m) { r->_errno = EBADF; return -1; }
    if (inject_in_read) { void (*f)(void *) = inject_in_read; inject_in_read = NULL; f(m); }
    int ret = m->type == 0 ? kernel_read(m->sce_uid, buf, n, 0, 0) : SCE_EBADF;
    drop(m);
    if (ret < 0) { r->_errno = to_errno(ret); return -1; }
    r->_errno = 0; return ret;
}
_off_t __real__lseek_r(struct _reent *r, int fd, _off_t offset, int whence) {
    Desc *m = grab(fd);
    if (!m) { r->_errno = EBADF; return -1; }
    long ret = m->type == 0 ? sceIoLseek32(m->sce_uid, (long)offset, whence) : SCE_EBADF;
    drop(m);
    if (ret < 0) { r->_errno = to_errno((int)ret); return -1; }
    return ret;
}
int __real__fstat_r(struct _reent *r, int fd, struct stat *st) {
    Desc *m = grab(fd);
    if (!m) { r->_errno = EBADF; return -1; }
    pthread_mutex_lock(&kernel);
    Handle *h = handle(m->sce_uid);
    int ok = h && h->state == 1;
    if (ok) { memset(st, 0, sizeof(*st)); st->st_size = files[h->file].size; }
    pthread_mutex_unlock(&kernel);
    drop(m);
    if (!ok) { r->_errno = EBADF; return -1; }
    return 0;
}
ssize_t __real_pread(int fd, void *buf, size_t n, off_t at) {
    Desc *m = grab(fd);
    if (!m) { errno = EBADF; return -1; }
    if (inject_in_read) { void (*f)(void *) = inject_in_read; inject_in_read = NULL; f(m); }
    int ret = at < 0 ? (int)0x80010016 : kernel_read(m->sce_uid, buf, n, (long)at, 1);
    drop(m);
    if (ret < 0) { errno = to_errno(ret); return -1; }
    errno = 0; return ret;
}
int close_fd(int fd) {
    sceKernelLockLwMutex(&_newlib_fd_mutex, 1, NULL);
    Desc *m = __vita_fdmap[fd]; __vita_fdmap[fd] = NULL;
    sceKernelUnlockLwMutex(&_newlib_fd_mutex, 1);
    assert(m); drop(m); return 0;
}
int dup_fd(int fd) {
    sceKernelLockLwMutex(&_newlib_fd_mutex, 1, NULL);
    int copy = -1;
    for (int i = 3; i < 256; ++i) if (!__vita_fdmap[i]) { __vita_fdmap[i] = __vita_fdmap[fd]; ++__vita_fdmap[fd]->ref_count; copy = i; break; }
    sceKernelUnlockLwMutex(&_newlib_fd_mutex, 1);
    return copy;
}

void (*inject_in_read)(void *entry);
void kill_handle(int uid) {
    pthread_mutex_lock(&kernel);
    Handle *h = handle(uid); assert(h && h->state); h->state = 2;
    pthread_mutex_unlock(&kernel);
}
int entry_uid(void *entry) { return ((Desc *)entry)->sce_uid; }
void set_entry_uid(void *entry, int uid) {
    sceKernelLockLwMutex(&_newlib_fd_mutex, 1, NULL);
    ((Desc *)entry)->sce_uid = uid;
    sceKernelUnlockLwMutex(&_newlib_fd_mutex, 1);
}
void mock_init(void) {
    pthread_mutexattr_t a; pthread_mutexattr_init(&a);
    pthread_mutexattr_settype(&a, PTHREAD_MUTEX_RECURSIVE); pthread_mutex_init(&fd_lock, &a);
}
''')

log = work / 'log.c'
log.write_text(r'''
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
typedef int SceUID;
typedef int64_t SceOff;
#define SCE_O_WRONLY 2
#define SCE_O_CREAT 0x200
#define SCE_O_APPEND 0x100
#define SCE_O_TRUNC 0x400
#define SCE_SEEK_END 2
static int next = 10, dead = -1, opens, closes, writes, appended;
static SceUID sceIoOpen(const char *p, int f, int m) { (void)p; (void)m; ++opens; assert(f & SCE_O_WRONLY); return next++; }
static int sceIoClose(SceUID fd) { ++closes; return 0; }
static SceOff sceIoLseek(SceUID fd, SceOff o, int w) { return fd == dead ? (SceOff)(int)0x80010009 : appended; }
static int sceIoWrite(SceUID fd, const void *d, size_t n) { assert(fd != dead); ++writes; appended += (int)n; return (int)n; }
static int sceIoRemove(const char *p) { return 0; }
static int sceIoRename(const char *a, const char *b) { return 0; }
static int sceClibSnprintf(char *o, size_t n, const char *f, ...) { o[0] = 0; return 0; }
#include "utils/bounded_log.h"
int main(void) {
    SceUID fd = -1;
    bounded_log_write(&fd, "runtime.log", "a", 1);
    assert(opens == 1 && writes == 1 && fd == 10);
    dead = 10;   /* standby kills the kept handle */
    bounded_log_write(&fd, "runtime.log", "bc", 2);
    assert(opens == 2 && closes == 1 && writes == 2 && fd == 11 && appended == 3);
    bounded_log_write(&fd, "runtime.log", "d", 1);
    assert(opens == 2 && writes == 3);
    puts("PASS log reopen");
    return 0;
}
''')

cc = shutil.which('gcc') or shutil.which('cc')
def build(src, out, *extra):
    subprocess.run([cc, '-std=gnu11', '-O1', '-g', '-Wall', '-Werror', '-Wno-unused-function',
                    '-Wno-unused-parameter', '-fsanitize=address,undefined', '-I', str(stub), '-I', str(SOURCE),
                    *extra, *[str(x) for x in src], '-o', str(out), '-pthread'], check=True)
build([harness, mock_c], work / 'fd')
for mode in ['0', '1', '2']:
    subprocess.run([str(work / 'fd'), mode], check=True, timeout=120)
log_stub = work / 'logstub'
(log_stub / 'psp2/io').mkdir(parents=True)
(log_stub / 'psp2/kernel').mkdir(parents=True)
for h in ['psp2/io/fcntl.h', 'psp2/io/stat.h', 'psp2/kernel/clib.h']:
    (log_stub / h).write_text('')
subprocess.run([cc, '-std=gnu11', '-Wall', '-Wno-unused-function', '-Wno-unused-parameter',
                '-I', str(log_stub), '-I', str(SOURCE), str(log), '-o', str(work / 'log')], check=True)
subprocess.run([str(work / 'log')], check=True, timeout=20)
shutil.rmtree(work)
print('PASS: standby-invalidated read handles reopen at their position; logs reopen')
