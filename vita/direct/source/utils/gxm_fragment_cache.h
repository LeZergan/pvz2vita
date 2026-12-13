#ifndef PVZ2_GXM_FRAGMENT_CACHE_H
#define PVZ2_GXM_FRAGMENT_CACHE_H
/* Linker-wrapped cache in front of the shader patcher's fragment program
 * creation; see gxm_fragment_cache.c. Counters reset on each read. */
/* On by default. Disabling only stops new lookups; purges keep running. */
void pvz2_fragment_cache_set_enabled(int enabled);
void pvz2_fragment_cache_take_stats(unsigned *hits, unsigned *misses, unsigned *purged);
#endif
