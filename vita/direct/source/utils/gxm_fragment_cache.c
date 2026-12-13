/* Remember vitaGL's patched fragment programs across blend-state changes.
 *
 * vitaGL keeps one patched fragment program per GL program and patches again
 * whenever the blend state, colour mask or render-target format differs from
 * that program's previous draw (setup_frag_program in custom_shaders.c). Every
 * toggle is a call to sceGxmShaderPatcherCreateFragmentProgram, a hash lookup
 * inside the shader patcher. Busy scenes interleave ordinary sprites with
 * additive hit flashes, glows and particles drawn by the same program, so that
 * lookup can run many times a frame. vitaGL already keeps its own table in front
 * of the patcher for vertex programs (vglCreateVertexProgram) for this reason;
 * this does the same for fragment programs, through the linker's --wrap.
 *
 * The patcher returns the same program for the same inputs, and so does this
 * table: a hit returns the program the patcher returned for that exact key.
 *
 * Lifetime. vitaGL never releases these programs one at a time. When a shader
 * is deleted it force-unregisters the shader's id, which destroys every program
 * patched from it whatever their reference counts. Entries are dropped before
 * the real call when their fragment id is unregistered, when the vertex program
 * they link against is unregistered, and when the program itself is released.
 * A hit therefore only returns a program the patcher still holds. A hit adds no
 * reference: nothing releases per create, so before this the count only grew.
 *
 * The table is guarded by a short spinlock and never held across a patcher
 * call. All of vitaGL's calls come from the render thread. */
#include "utils/gxm_fragment_cache.h"

#include <stdint.h>
#include <string.h>
#include <psp2/gxm.h>
#include <psp2/kernel/threadmgr.h>

#define SETS 128u
#define WAYS 4u

typedef struct {
    SceGxmShaderPatcher *patcher;
    SceGxmShaderPatcherId id;
    const SceGxmProgram *vertex;
    uint32_t blend;
    uint32_t format;
    uint16_t msaa;
    uint8_t has_blend;
    uint8_t used;
    SceGxmFragmentProgram *program;
} Entry;

static Entry g_entries[SETS][WAYS];
static uint8_t g_victim[SETS];
static int g_lock;
static unsigned g_hits, g_misses, g_purged;
static int g_enabled = 1;

int __real_sceGxmShaderPatcherCreateFragmentProgram(SceGxmShaderPatcher *, SceGxmShaderPatcherId,
    SceGxmOutputRegisterFormat, SceGxmMultisampleMode, const SceGxmBlendInfo *,
    const SceGxmProgram *, SceGxmFragmentProgram **);
int __real_sceGxmShaderPatcherReleaseFragmentProgram(SceGxmShaderPatcher *, SceGxmFragmentProgram *);
int __real_sceGxmShaderPatcherUnregisterProgram(SceGxmShaderPatcher *, SceGxmShaderPatcherId);
int __real_sceGxmShaderPatcherForceUnregisterProgram(SceGxmShaderPatcher *, SceGxmShaderPatcherId);

static void lock(void) {
    while (__atomic_exchange_n(&g_lock, 1, __ATOMIC_ACQUIRE)) sceKernelDelayThread(0);
}
static void unlock(void) { __atomic_store_n(&g_lock, 0, __ATOMIC_RELEASE); }

static unsigned set_of(SceGxmShaderPatcherId id, const SceGxmProgram *vertex, uint32_t blend,
                       uint32_t format, uint32_t msaa) {
    uint32_t h = (uint32_t)(uintptr_t)id * 0x9E3779B1u;
    h ^= (uint32_t)(uintptr_t)vertex * 0x85EBCA6Bu;
    h ^= blend * 0xC2B2AE35u;
    h ^= (format << 4 | msaa) * 0x27D4EB2Fu;
    h ^= h >> 15;
    h *= 0x2C1B3C6Du;
    return (h >> 16) & (SETS - 1u);
}

static int same(const Entry *e, SceGxmShaderPatcher *patcher, SceGxmShaderPatcherId id,
                const SceGxmProgram *vertex, uint32_t blend, uint8_t has_blend,
                uint32_t format, uint32_t msaa) {
    return e->used && e->id == id && e->vertex == vertex && e->blend == blend &&
           e->has_blend == has_blend && e->format == format && e->msaa == msaa &&
           e->patcher == patcher;
}

int __wrap_sceGxmShaderPatcherCreateFragmentProgram(SceGxmShaderPatcher *patcher,
        SceGxmShaderPatcherId id, SceGxmOutputRegisterFormat format, SceGxmMultisampleMode msaa,
        const SceGxmBlendInfo *blend_info, const SceGxmProgram *vertex,
        SceGxmFragmentProgram **out) {
    uint32_t blend = 0;
    const uint8_t has_blend = blend_info != NULL;
    if (has_blend) memcpy(&blend, blend_info, sizeof(blend));
    if (!g_enabled || !patcher || !id || !out)
        return __real_sceGxmShaderPatcherCreateFragmentProgram(patcher, id, format, msaa,
                                                               blend_info, vertex, out);
    const unsigned set = set_of(id, vertex, blend, (uint32_t)format, (uint32_t)msaa);

    lock();
    for (unsigned w = 0; w < WAYS; ++w) {
        const Entry *e = &g_entries[set][w];
        if (same(e, patcher, id, vertex, blend, has_blend, (uint32_t)format, (uint32_t)msaa)) {
            *out = e->program;
            ++g_hits;
            unlock();
            return 0;
        }
    }
    unlock();

    const int rc = __real_sceGxmShaderPatcherCreateFragmentProgram(patcher, id, format, msaa,
                                                                   blend_info, vertex, out);
    if (rc != 0 || !*out) return rc;

    lock();
    ++g_misses;
    Entry *slot = NULL;
    for (unsigned w = 0; w < WAYS && !slot; ++w)
        if (!g_entries[set][w].used) slot = &g_entries[set][w];
    if (!slot) slot = &g_entries[set][g_victim[set]++ % WAYS];
    *slot = (Entry){ .patcher = patcher, .id = id, .vertex = vertex, .blend = blend,
                     .format = (uint32_t)format, .msaa = (uint16_t)msaa,
                     .has_blend = has_blend, .used = 1, .program = *out };
    unlock();
    return rc;
}

/* Drop every entry patched from this fragment id or linked against this
 * vertex program before the patcher can destroy or reuse them. */
static void purge_id(SceGxmShaderPatcherId id) {
    const SceGxmProgram *program = id ? sceGxmShaderPatcherGetProgramFromId(id) : NULL;
    lock();
    for (unsigned s = 0; s < SETS; ++s)
        for (unsigned w = 0; w < WAYS; ++w) {
            Entry *e = &g_entries[s][w];
            if (e->used && (e->id == id || (program && e->vertex == program))) {
                memset(e, 0, sizeof(*e));
                ++g_purged;
            }
        }
    unlock();
}

int __wrap_sceGxmShaderPatcherUnregisterProgram(SceGxmShaderPatcher *patcher, SceGxmShaderPatcherId id) {
    purge_id(id);
    return __real_sceGxmShaderPatcherUnregisterProgram(patcher, id);
}

int __wrap_sceGxmShaderPatcherForceUnregisterProgram(SceGxmShaderPatcher *patcher, SceGxmShaderPatcherId id) {
    purge_id(id);
    return __real_sceGxmShaderPatcherForceUnregisterProgram(patcher, id);
}

int __wrap_sceGxmShaderPatcherReleaseFragmentProgram(SceGxmShaderPatcher *patcher,
                                                     SceGxmFragmentProgram *program) {
    lock();
    for (unsigned s = 0; s < SETS; ++s)
        for (unsigned w = 0; w < WAYS; ++w) {
            Entry *e = &g_entries[s][w];
            if (e->used && e->program == program) {
                memset(e, 0, sizeof(*e));
                ++g_purged;
            }
        }
    unlock();
    return __real_sceGxmShaderPatcherReleaseFragmentProgram(patcher, program);
}

void pvz2_fragment_cache_set_enabled(int enabled) {
    __atomic_store_n(&g_enabled, enabled ? 1 : 0, __ATOMIC_RELEASE);
}

void pvz2_fragment_cache_take_stats(unsigned *hits, unsigned *misses, unsigned *purged) {
    lock();
    *hits = g_hits; *misses = g_misses; *purged = g_purged;
    g_hits = g_misses = g_purged = 0;
    unlock();
}
