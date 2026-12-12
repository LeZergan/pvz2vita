/* Persistent cache of compiled shader pairs.
 *
 * vitaGL assigns varying semantics while translating a vertex/fragment pair,
 * so a compiled shader is only valid next to the exact partner it was compiled
 * with. Entries are therefore keyed by the exact patched vertex and fragment
 * sources together, and a load compares both sources byte for byte.
 *
 * Layout: <root>/<build key>/<pair key>.spc. The build key covers everything
 * outside the sources that shapes the binary (vitaGL/vitaShaRK libraries,
 * compiler options, the system compiler module). Directories for other build
 * keys are removed on the first store of a session.
 *
 * A file is written to <pair key>.tmp, synced and renamed into place, so a
 * crash leaves either no entry or a complete one. Every load is still checked
 * (size, build key, checksum, exact sources and the caller's binary check)
 * and a file that fails is deleted and recompiled, never used.
 */
#ifndef PVZ2_SHADER_CACHE_H
#define PVZ2_SHADER_CACHE_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Returns nonzero when a serialized vitaGL shader blob is safe to hand to
 * glShaderBinary. `fragment` selects the expected program type. */
typedef int (*pvz2_shader_blob_check_fn)(const void *blob, size_t len, int fragment);

typedef struct {
    void *buffer;           /* owned; release with pvz2_shader_cache_release */
    const void *vertex;     /* 8-byte aligned inside buffer */
    size_t vertex_len;
    const void *fragment;   /* 8-byte aligned inside buffer */
    size_t fragment_len;
} Pvz2ShaderCacheEntry;

typedef struct {
    unsigned hits, misses, rejected, stored, store_failed;
} Pvz2ShaderCacheStats;

#define PVZ2_SHADER_CACHE_MAX_PART (512u * 1024u)
#define PVZ2_SHADER_CACHE_MAX_FILES 512u

uint64_t pvz2_shader_cache_hash(uint64_t seed, const void *data, size_t len);

/* Enables the cache. `root` must exist or be creatable with one mkdir. */
void pvz2_shader_cache_configure(const char *root, uint64_t build_key,
                                 pvz2_shader_blob_check_fn check);
void pvz2_shader_cache_disable(void);
int pvz2_shader_cache_enabled(void);

int pvz2_shader_cache_load(const char *vertex_src, size_t vertex_src_len,
                           const char *fragment_src, size_t fragment_src_len,
                           Pvz2ShaderCacheEntry *out);
void pvz2_shader_cache_release(Pvz2ShaderCacheEntry *entry);

int pvz2_shader_cache_store(const char *vertex_src, size_t vertex_src_len,
                            const char *fragment_src, size_t fragment_src_len,
                            const void *vertex_bin, size_t vertex_bin_len,
                            const void *fragment_bin, size_t fragment_bin_len);

/* Copies and resets the counters. */
void pvz2_shader_cache_take_stats(Pvz2ShaderCacheStats *out);

#ifdef __cplusplus
}
#endif

#endif
