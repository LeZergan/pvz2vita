/* Survive standby with files open.
 *
 * Without the FdFix plugin, the Vita invalidates a homebrew's open handles on
 * the memory card when the console sleeps. The game keeps its main OBB stream
 * (stdio), resource containers and up to 16 cached asset descriptors open for
 * the whole session, so every read after a resume would fail.
 *
 * Newlib keeps each descriptor's path and open flags, but the file position
 * lives only in the dead kernel handle. These link-time wrappers (--wrap) track
 * that position for every newlib descriptor. When a call on a read-only file
 * fails, the file is reopened at the tracked position, the new handle is
 * swapped into newlib's descriptor table under newlib's own lock, and the call
 * is retried once. Normal calls only pay a table load and a relaxed store.
 *
 * Writable descriptors are never reopened: saves keep their own guarded commit
 * path (save_guard.c), which reports such a failure instead of hiding it.
 * scripts/check-fd-resume.py and check-fd-resume-arm.py drive this file. */
#include "utils/fd_resume.h"

#include <errno.h>
#include <fcntl.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <reent.h>

#ifdef PVZ2_FD_RESUME_HOST
#include "fd_resume_host.h"
#else
#include <psp2/io/fcntl.h>
#include <psp2/kernel/threadmgr/lw_mutex.h>
#include "utils/telemetry.h"
#define FD_LOG(...) telemetry_log("IO", __VA_ARGS__)
#endif

/* newlib/libc/sys/vita/vitadescriptor.h, as built into the pinned SDK's
 * libc.a (verified by check-fd-resume-arm.py against the linked loader). */
#define FD_TABLE 256
#define FD_TYPE_FILE 0
typedef struct {
    int sce_uid;
    uint8_t type;        /* DescriptorTypes, a one-byte enum in this ABI */
    uint8_t pad[3];
    int ref_count;
    char *filename;
    int flags;
} NewlibFd;
#if defined(__arm__)
_Static_assert(sizeof(NewlibFd) == 20, "newlib Vita descriptor layout");
#endif

extern NewlibFd *__vita_fdmap[FD_TABLE];
extern NewlibFd __vita_fdmap_pool[FD_TABLE];
extern SceKernelLwMutexWork _newlib_fd_mutex;

_ssize_t __real__read_r(struct _reent *, int, void *, size_t);
_off_t __real__lseek_r(struct _reent *, int, _off_t, int);
int __real__open_r(struct _reent *, const char *, int, int);
int __real__fstat_r(struct _reent *, int, struct stat *);
ssize_t __real_pread(int, void *, size_t, off_t);

/* Per descriptor-table entry, shared by dup'ed numbers as the kernel handle
 * is: its position (sceIoLseek32 positions fit in 32 bits) and its wrapped
 * calls in progress, counted in two phases. A replaced handle must not be
 * closed while a call that may have read it is still running: the kernel
 * could hand its number to another open. Each swap flips the entry's phase
 * and leaves the dead handle with the phase it ends; the last call counted
 * in that phase closes it, however busy the descriptor stays. */
#define FD_GRAVES 64
/* The handoff is a store-then-load on both sides (a call counts itself, then
 * reads the phase and handle; a swap stores the handle and phase, then the
 * closer reads the count), which only sequential consistency keeps from
 * missing each other. On ARMv7 its loads and read-modify-writes compile to
 * the same barriers as acquire/release; only the rare swap stores add one. */
#define FD_ORDER __ATOMIC_SEQ_CST
/* Attempts per call: a reopen by another thread can straddle a second
 * standby and install a handle that is already dead. */
#define FD_RETRIES 4
static uint32_t g_pos[FD_TABLE];
static uint32_t g_busy[FD_TABLE][2];
static uint8_t g_phase[FD_TABLE];
static int g_dead[FD_TABLE][2];                        /* under _newlib_fd_mutex */
static struct { int uid, slot; } g_grave[FD_GRAVES];   /* under _newlib_fd_mutex */
static unsigned g_graves;
static unsigned g_reopened, g_failed, g_logged, g_leaked;
static int g_layout_bad;

static NewlibFd *fd_entry(int fd) {
    return fd >= 0 && fd < FD_TABLE ? __atomic_load_n(&__vita_fdmap[fd], __ATOMIC_ACQUIRE) : NULL;
}
static int fd_slot(NewlibFd *m) {
    const ptrdiff_t slot = m ? m - __vita_fdmap_pool : -1;
    return slot >= 0 && slot < FD_TABLE ? (int)slot : -1;
}

typedef struct { int slot, phase, uid; } FdCall;

static void fd_leave(const FdCall *c);

/* Count the call before newlib reads the handle, so a swap can tell which
 * calls might still be using the old one. A call is only counted in a phase
 * that was still current after its count went up: one that raced a flip
 * moves to the new phase before reading any handle. */
static FdCall fd_enter(int fd) {
    NewlibFd *m = fd_entry(fd);
    FdCall c = { fd_slot(m), 0, -1 };
    if (c.slot < 0) return c;
    for (;;) {
        c.phase = __atomic_load_n(&g_phase[c.slot], FD_ORDER);
        __atomic_fetch_add(&g_busy[c.slot][c.phase], 1, FD_ORDER);
        if (__atomic_load_n(&g_phase[c.slot], FD_ORDER) == c.phase) break;
        fd_leave(&c);
    }
    c.uid = __atomic_load_n(&m->sce_uid, FD_ORDER);
    return c;
}
static void fd_leave(const FdCall *c) {
    if (c->slot < 0 || __atomic_sub_fetch(&g_busy[c->slot][c->phase], 1, FD_ORDER)) return;
    if (!__atomic_load_n(&g_dead[c->slot][c->phase], FD_ORDER) &&
        !__atomic_load_n(&g_graves, FD_ORDER)) return;
    int dead[FD_GRAVES + 1], n = 0;
    sceKernelLockLwMutex(&_newlib_fd_mutex, 1, NULL);
    /* Recheck under the lock, which every swap holds. */
    uint32_t *busy = g_busy[c->slot];
    if (!__atomic_load_n(&busy[c->phase], FD_ORDER) && g_dead[c->slot][c->phase] > 0) {
        dead[n++] = g_dead[c->slot][c->phase];
        __atomic_store_n(&g_dead[c->slot][c->phase], 0, FD_ORDER);
    }
    if (!__atomic_load_n(&busy[0], FD_ORDER) && !__atomic_load_n(&busy[1], FD_ORDER)) {
        int taken = 0;
        for (int i = 0; i < FD_GRAVES; ++i) {
            if (g_grave[i].uid > 0 && g_grave[i].slot == c->slot) {
                dead[n++] = g_grave[i].uid;
                g_grave[i].uid = 0;
                ++taken;
            }
        }
        __atomic_sub_fetch(&g_graves, (unsigned)taken, FD_ORDER);
    }
    sceKernelUnlockLwMutex(&_newlib_fd_mutex, 1);
    for (int i = 0; i < n; ++i) sceIoClose(dead[i]);
}

/* Under _newlib_fd_mutex, right after the swap: park the dead handle until
 * every call that may have read it has finished. */
static void fd_retire(int slot, int dead) {
    const int cur = g_phase[slot], other = cur ^ 1;
    /* Calls still counted in the other phase started before the previous
     * swap and may hold any handle since; wait for them instead. (Its dead
     * handle being gone already implies none are left; checked anyway.) */
    if (!__atomic_load_n(&g_busy[slot][other], FD_ORDER) && !g_dead[slot][other] &&
        !g_dead[slot][cur]) {
        __atomic_store_n(&g_dead[slot][cur], dead, FD_ORDER);
        __atomic_store_n(&g_phase[slot], (uint8_t)other, FD_ORDER);
        return;
    }
    for (int i = 0; i < FD_GRAVES; ++i) {
        if (g_grave[i].uid <= 0) {
            g_grave[i].uid = dead;
            g_grave[i].slot = slot;
            __atomic_add_fetch(&g_graves, 1, FD_ORDER);
            return;
        }
    }
    /* Leave it open rather than risk closing a handle in use. */
    __atomic_fetch_add(&g_leaked, 1, __ATOMIC_RELAXED);
}

/* Argument errors repeat on any handle; everything else may be a dead one. */
static int may_be_stale(int error) {
    return error != EINVAL && error != EFAULT && error != ESPIPE &&
           error != EOVERFLOW && error != EISDIR;
}

/* Called inside a counted call after the handle *uid failed. Returns 1 with
 * *uid set to the handle to retry with (reopened here, or by another thread
 * since), 0 when the call should fail as it did. */
static int fd_reopen(int fd, int slot, int *uid) {
    const int failed_uid = *uid;
    char path[512];
    uint32_t position = 0;
    int current = -1, eligible = 0;
    NewlibFd *m = &__vita_fdmap_pool[slot];
    if (__atomic_load_n(&g_layout_bad, __ATOMIC_RELAXED)) return 0;
    sceKernelLockLwMutex(&_newlib_fd_mutex, 1, NULL);
    if (fd_entry(fd) == m && m->type == FD_TYPE_FILE && m->filename &&
        (m->flags & O_ACCMODE) == O_RDONLY && strlen(m->filename) < sizeof(path)) {
        eligible = 1;
        current = m->sce_uid;
        strcpy(path, m->filename);
        position = __atomic_load_n(&g_pos[slot], __ATOMIC_RELAXED);
    }
    sceKernelUnlockLwMutex(&_newlib_fd_mutex, 1);
    if (!eligible) return 0;
    if (current != failed_uid) { *uid = current; return 1; }

    /* Storage work stays outside newlib's lock. */
    const SceUID fresh = sceIoOpen(path, SCE_O_RDONLY, 0);
    if (fresh < 0 || sceIoLseek32(fresh, (long)position, SCE_SEEK_SET) != (long)position) {
        if (fresh >= 0) sceIoClose(fresh);
        if (__atomic_fetch_add(&g_failed, 1, __ATOMIC_RELAXED) < 4)
            FD_LOG("could not reopen %s after a failed read (0x%08x)", path, (unsigned)fresh);
        return 0;
    }
    int outcome = 0;
    sceKernelLockLwMutex(&_newlib_fd_mutex, 1, NULL);
    if (fd_entry(fd) == m && m->filename) {
        if (m->sce_uid == failed_uid) {
            __atomic_store_n(&m->sce_uid, fresh, FD_ORDER);
            if (failed_uid > 0) fd_retire(slot, failed_uid);
            *uid = fresh;
            outcome = 2;
        } else {
            *uid = m->sce_uid;   /* another thread got there first */
            outcome = 1;
        }
    }
    sceKernelUnlockLwMutex(&_newlib_fd_mutex, 1);
    if (outcome != 2) {
        sceIoClose(fresh);
        return outcome;
    }
    __atomic_fetch_add(&g_reopened, 1, __ATOMIC_RELAXED);
    if (__atomic_fetch_add(&g_logged, 1, __ATOMIC_RELAXED) < 8)
        FD_LOG("reopened %s at %u after its handle stopped working", path, (unsigned)position);
    return 1;
}

int __wrap__open_r(struct _reent *r, const char *file, int flags, int mode) {
    const int fd = __real__open_r(r, file, flags, mode);
    NewlibFd *m = fd >= 0 ? fd_entry(fd) : NULL;
    const int slot = fd_slot(m);
    if (slot >= 0) {
        __atomic_store_n(&g_pos[slot], 0, __ATOMIC_RELAXED);
        /* A different SDK layout must disable reopening, never misuse it. */
        if (m->type == FD_TYPE_FILE && (m->sce_uid <= 0 || m->flags != flags) &&
            !__atomic_exchange_n(&g_layout_bad, 1, __ATOMIC_RELAXED))
            FD_LOG("descriptor layout differs from this build; reopening disabled");
    }
    return fd;
}

_ssize_t __wrap__read_r(struct _reent *r, int fd, void *buf, size_t size) {
    const FdCall c = fd_enter(fd);
    _ssize_t got = __real__read_r(r, fd, buf, size);
    for (int uid = c.uid, n = 0; got < 0 && n < FD_RETRIES && c.slot >= 0 &&
         may_be_stale(r->_errno) && fd_reopen(fd, c.slot, &uid); ++n)
        got = __real__read_r(r, fd, buf, size);
    if (got > 0 && c.slot >= 0) __atomic_fetch_add(&g_pos[c.slot], (uint32_t)got, __ATOMIC_RELAXED);
    fd_leave(&c);
    return got;
}

_off_t __wrap__lseek_r(struct _reent *r, int fd, _off_t offset, int whence) {
    const FdCall c = fd_enter(fd);
    _off_t at = __real__lseek_r(r, fd, offset, whence);
    for (int uid = c.uid, n = 0; at < 0 && n < FD_RETRIES && c.slot >= 0 &&
         may_be_stale(r->_errno) && fd_reopen(fd, c.slot, &uid); ++n)
        at = __real__lseek_r(r, fd, offset, whence);
    if (at >= 0 && c.slot >= 0) __atomic_store_n(&g_pos[c.slot], (uint32_t)at, __ATOMIC_RELAXED);
    fd_leave(&c);
    return at;
}

ssize_t __wrap_pread(int fd, void *buf, size_t size, off_t offset) {
    const FdCall c = fd_enter(fd);
    ssize_t got = __real_pread(fd, buf, size, offset);
    for (int uid = c.uid, n = 0; got < 0 && n < FD_RETRIES && c.slot >= 0 &&
         may_be_stale(errno) && fd_reopen(fd, c.slot, &uid); ++n)
        got = __real_pread(fd, buf, size, offset);
    fd_leave(&c);
    return got;
}

int __wrap__fstat_r(struct _reent *r, int fd, struct stat *st) {
    const FdCall c = fd_enter(fd);
    int rc = __real__fstat_r(r, fd, st);
    for (int uid = c.uid, n = 0; rc < 0 && n < FD_RETRIES && c.slot >= 0 &&
         may_be_stale(r->_errno) && fd_reopen(fd, c.slot, &uid); ++n)
        rc = __real__fstat_r(r, fd, st);
    fd_leave(&c);
    return rc;
}

unsigned pvz2_fd_resume_reopened(void) {
    return __atomic_load_n(&g_reopened, __ATOMIC_RELAXED);
}
unsigned pvz2_fd_resume_failed(void) {
    return __atomic_load_n(&g_failed, __ATOMIC_RELAXED);
}
