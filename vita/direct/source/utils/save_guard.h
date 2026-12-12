#ifndef PVZ2_SAVE_GUARD_H
#define PVZ2_SAVE_GUARD_H
/* Crash-safe persistence for the game's save directory (userdata/No_Backup).
 *
 * Vita newlib's rename() deletes the destination before sceIoRename, and the
 * game may also rewrite a save in place. Either way an app close, crash or
 * power loss at the wrong moment used to leave no save or a truncated one.
 *
 * Every replacement here first stages the current file as <name>.pvz2vita-old
 * (an atomic rename, or a synced copy for in-place updates). The stage is
 * removed only after the new contents were written, flushed and synced; a
 * failed write, flush, sync or close restores it and reports the failure to
 * the game instead of success. Startup recovery restores a staged original
 * when the visible save is missing or incomplete.
 *
 * All paths are Vita paths, already remapped from Android. Functions are
 * thread-safe; the table lock is never held across file I/O. */
#include <stddef.h>
#include <stdio.h>
#include <sys/types.h>

/* Staged by rename (the new file replaces it whole): validated at startup. */
#define PVZ2_SAVE_GUARD_OLD ".pvz2vita-old"
/* Staged by copy (in-place update): always restored after an interruption. */
#define PVZ2_SAVE_GUARD_COPY ".pvz2vita-copy"
#define PVZ2_SAVE_GUARD_BAD ".pvz2vita-bad"

#ifdef __cplusplus
extern "C" {
#endif

/* Root of the guarded tree, e.g. DATA_PATH "No_Backup/". Default is that. */
void pvz2_save_guard_set_root(const char *root);
int pvz2_save_guard_applies(const char *path);

/* Before opening for write. Returns a token for the open/track/abort calls:
 * opaque bits, 0 when nothing was staged or tracked state is not needed. */
int pvz2_save_guard_prepare(const char *path, int truncating, int creating);
/* The open failed: undo prepare (restores the staged original). */
void pvz2_save_guard_abort(const char *path, int token);
void pvz2_save_guard_track_fd(int fd, const char *path, int token);
void pvz2_save_guard_track_file(FILE *file, const char *path, int token);

/* Before any write/truncate on a descriptor (stages in-place updates). */
void pvz2_save_guard_before_write(int fd);
/* Record a write result for a tracked descriptor (short or failed write). */
void pvz2_save_guard_note_write(int fd, size_t requested, ssize_t written);
/* Result of fsync/ftruncate on a descriptor; a failure is kept for close. */
void pvz2_save_guard_note_result(int fd, int result);

/* Close helpers. *tracked is set when the guard owned the close; otherwise
 * the caller performs its usual close. fclose also covers a stream made by
 * fdopen() over a tracked descriptor. A failed commit returns -1/EOF with
 * errno set and the previous save restored. */
int pvz2_save_guard_close(int fd, int *tracked);
int pvz2_save_guard_fclose(FILE *file, int *tracked);

/* Replace dst with src without a window where dst is missing. Returns -2
 * when not applicable (caller uses its normal rename). */
int pvz2_save_guard_rename(const char *src, const char *dst);

/* Startup, before any game thread: resolve interrupted replacements.
 * Returns the number of files restored. */
int pvz2_save_guard_recover(void);

#ifdef __cplusplus
}
#endif
#endif
