# RC30 Vita check

RC30 has not run on a Vita or Vita3K yet. It changes saving, frame pacing,
texture formats and shader compilation, so this first device pass matters.
Back up `ux0:data/pvz2/userdata/`, install RC30 over RC29, keep the game files,
and create `ux0:data/pvz2/logging/` for the first runs.

1. Launch. Confirm `loader.log` shows `452-v1.1-rc30`. Text, shadows, glows
   and other soft edges must look as in RC29. If edges turn into boxes or go
   missing, create `userdata/alpha_rgba.txt`, relaunch and report both results.
   For wrong colors or banding, try `userdata/packed_rgba.txt` the same way.
2. Play a level, close the game and relaunch. The second launch should log
   `[SHADERS] ... disk_hit=` above zero and reach the map at least as fast.
   Deleting `userdata/shader_cache/` must be harmless.
3. Complete a level, close from the PS button menu and relaunch: progress must
   remain. A `[SAVE]` line reporting a failed write or rollback is a bug report.
4. Play a busy wave and Zen Garden. Compare smoothness with RC29 on the same
   save. Frame reports' `[GPU]` line shows `vtx_over` (should stay 0),
   `big_rgba_half` (art halved for lack of memory; should usually be 0) and
   `tex16` (16-bit images kept native; report the value either way). Note
   the lowest `heap_free` on the `[PERF]` line and `ram` on `[GPU]` during
   the longest session; they show which memory pool has room to spare.
5. Check pause, suspend/resume, audio, pointer/touch, seed-tray controls,
   the boot settings and keyboard input as in RC29.
6. Without FdFix: put the Vita to sleep for a minute during a level and on
   the map, wake it, then start a level you have not loaded this session and
   open the almanac. Report any `[IO]` line from `loader.log` and the
   `[ASSETIO]` `reopened=` count from the frame reports.

For problems include `loader.log` (and `.previous`), `stall.log`, `runtime.log`,
`jni.log` and the matching Vita core dump, plus world/level, mod and steps.
Fallback switches are listed in `INSTALL.txt`. Do not attach proprietary game
data or private saves to public issues.

See [setup](../README.md#setup), [settings](settings.md) and
[RC30 notes](release-notes-v1.1-rc30.md).

## Historical RC4 device check

Install the new VPK over v1.0 and keep the game files and `userdata/`.
Back up `userdata/` before testing. No data conversion or fresh save is required.

### Evidence available at RC4

The September 9 RC1 device run confirms the UTC-4 conversion fix and reaches
8,400 frames, then stops reporting after a level transition. The supplied log
does not identify the blocked call. RC2 fixes a reproduced SDK condition-lock
leak, condition attributes and Android pthread errors, and adds bounded stall
snapshots. See [the transition diagnosis](level-transition-stall.md).

The newer Zen Garden ZIP is an RC2 run ending after frame 26,400. It contains
only `loader.log`; the separate wait snapshots are missing. Workers were active
on both cores 1/2 and the audio queue showed no starvation before reporting stopped.

RC3 additionally resolves 32 previously missing imports, preserves requested
worker stack sizes, and supplies thread stack/priority query outputs.
[The runtime audit](runtime-import-audit.md) records what was reproduced and
what remains unknown. All 25 local checks pass; this does not establish a fix
for every physical Vita stall.

RC4 fixes a further reproduced graphics cleanup bug: the old program-validity
stub answered true for handle zero, allowing an unchecked driver deletion.
Eight targeted checks pass on RC4, including the compiled game cleanup, native
driver bounds, and earlier ARM regressions. See [graphics cleanup](program-cleanup.md).

### RC4 device route

1. Launch with your normal console timezone. Confirm the log build is
   `452-v1.1-rc4`; `[IMPORTS] unresolved=0` confirms import resolution and the
   `[TIME]` line records the actual offset and a successful
   epoch conversion into the 44-byte Android structure.
2. Load the existing profile, finish Ancient Egypt level 2 and return to the map.
   Play several levels consecutively without restarting; include another level
   that previously stalled.
   Enter and leave Zen Garden several times, including after completing a level.
3. Leave a menu idle, resume touch, and suspend/resume the Vita.
4. Play Ancient Egypt Zomboss and a busy wave when available.
5. Finish a level, close/reopen the game and verify saved progress.

Keep `userdata/loader.log` before relaunching after a failure; include `userdata/stall.log`, its `.previous` copy if present, and the matching
Vita core dump. Each port log is capped at 2 MiB plus one previous copy. Do not
attach proprietary game files or private saves to a public source issue.

### Worker counters

`[PIXELS] worker=... mask=...` records startup affinity. Positive `worker_px` in
a frame report confirms completed helper work; zero is normal when no texture
conversion was needed. `[THREADS]` reports kernel runtime and affinity samples.
Compare FPS on the same save and scene; the ABI checks do not measure Vita FPS.

`[ASSETIO]` shows resource requests and cache extraction progress without taking
the resource lock. If the flower continues animating while loading never ends,
these reports can distinguish progressing extraction from an unchanged resource
state. The separate stall observer reports when completed frames stop instead.
