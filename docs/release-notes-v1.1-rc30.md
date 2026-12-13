# Plants vs. Zombies 2 - PS Vita v1.1 RC30 (`452-v1.1-rc30`)

Untested on hardware. Every change below is compiled and host/ARM-checked
only; no loading, memory or FPS result has been measured on a Vita.

- **Saves:** each save write keeps the previous file until the new one is
  complete and synced. An interrupted write is rolled back at the next boot, and
  a failed write is reported to the game instead of a false success.
- **Frame pacing:** each frame is released on a display vblank, every second
  one, instead of drifting against a 33.3 ms timer.
- **Textures:** ETC1 art is sampled natively by the GPU, alpha masks stay 8-bit
  and RGBA4444/RGB565 art stays 16-bit, all at full resolution, instead of being
  expanded to RGBA. Large RGBA art stays full size while it fits in video
  memory (VRAM) with 32 MiB to spare, and is halved otherwise, as RC29 always
  did. It is never placed in main RAM, which the GPU samples more slowly.
- **Boot:** the 1.5-second window for the settings buttons no longer holds up
  every launch; it runs while the game library loads.
- **Loading:** resource blocks already unpacked to `userdata/cache/` are no
  longer read back in full on each launch to be checked. Extraction now syncs
  each block to the card before marking it complete, so later launches check
  only the size and the much smaller compressed source. Caches from older
  builds get one last full check.
- **Shaders:** compiled shader pairs are stored in `userdata/shader_cache/` and
  reused on later launches, avoiding repeat compiles.
- **Busy scenes:** the vertex pool stays at vitaGL's 32 MiB default, as in RC29.
  Earlier RC30 test builds cut it to 12 MiB. When a frame overflows its share,
  every later draw in that frame takes a slower allocation, and big waves and
  plant food effects are the frames most likely to do so. Frame reports log its
  peak use and any overflows (`vtx_peak`, `vtx_over`). The cache that skips
  repeated sprite color and sampler uploads now holds 512 entries instead of
  128, so busy frames with many shaders stop evicting it. The CPU now stays at
  500 MHz (444 MHz where the system refuses 500) instead of dropping to 444 MHz
  after a few calm seconds. Previously the first heavy frame of each wave ran at
  the lower clock and also paid for the clock switch. vitaGL patches a shader
  again whenever the blend mode changes between draws with the same program,
  as when additive hit flashes, glows and particles are drawn between ordinary
  sprites. Patched shaders are now kept and reused for each blend mode instead.
  `[SHADERS] frag_hit` counts the re-patches avoided. If the game calls
  glFinish or glFlush, vitaGL ends its current batch of GPU work there, and
  glFinish also makes the CPU wait until the GPU is idle. Called every frame,
  that makes a frame take game time plus GPU time instead of the longer of the
  two. Both calls are now skipped; vitaGL already orders and synchronizes its
  own work. It is not yet known whether this game calls them: `[GPU]
  finish_skip` and `flush_skip` count them, next to the draw calls per frame
  (`draws_avg`, `draws_max`).
- **Memory:** ETC1, alpha and 16-bit uploads no longer
  make RGBA8 copies (16 MiB for a 2048x2048 image) in the game's own 160 MiB
  heap, the heap whose exhaustion earlier crash dumps show. Whether that avoids
  those crashes is not yet tested.
- **Standby:** without the FdFix plugin, the Vita invalidates files a homebrew
  keeps open while it sleeps. The game keeps its OBB and resource files open,
  so a level loaded after standby could fail to read them. Such read-only files
  are now reopened at the same position when a read fails, and logged as
  `[IO] reopened`. Untested on a Vita; with FdFix installed it never triggers.
- **Stability:** fixes from the jessperler88 fork, offline mode covering every
  socket import, and NULL-path guards found by static analysis. The CPU feature
  query (`getauxval`) no longer reports hardware divide and VFPv4, which the
  Vita's CPU lacks; code that trusted them would stop on an undefined
  instruction.
- **Build:** builds against the current softfp VitaSDK; CI now produces a VPK.

Fallback switches for each new behaviour are listed in `INSTALL.txt`.
Pause and resume notifications to the game are unchanged from RC29.
