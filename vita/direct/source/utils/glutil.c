/*
 * Copyright (C) 2021      Andy Nguyen
 * Copyright (C) 2021      Rinnegatamante
 * Copyright (C) 2022-2023 Volodymyr Atamanenko
 *
 * This software may be modified and distributed under the terms
 * of the MIT license. See the LICENSE file for details.
 */

#include "utils/glutil.h"
#include "utils/boot_check.h"
#include "utils/texture_marks.h"
#include "utils/telemetry.h"
#include "utils/pixel_workers.h"
#include "utils/vblank_pacer.h"
#include "utils/etc1_native.h"
#include "utils/controller.h"
#include "utils/fps_preference.h"
#include "utils/sprite_uniforms.h"
#include "utils/gxm_fragment_cache.h"
#include "utils/shader_cache.h"

#include "reimpl/egl.h"
#include "utils/utils.h"
#include "utils/dialog.h"
#include "utils/logger.h"
#include "utils/launch_state.h"
#include "utils/loading_screen.h"
#include "java_runtime.h"
/* Frame-level timings are in main_452.c. The old per-draw watchdog recorded
 * thread IDs and timestamps through syscalls for every sprite submission. */
#ifndef PVZ2_GL_PHASE_DIAGNOSTICS
#define launch_state_mark_draw(...) ((void)0)
#define launch_state_mark_gl_phase(...) ((void)0)
#endif
#ifdef USE_PVR_PSP2
#include <GLES2/gl2ext.h>
#ifndef GL_DEPTH24_STENCIL8
#define GL_DEPTH24_STENCIL8 GL_DEPTH_STENCIL
#endif
#endif

#include <stdio.h>
#include <malloc.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <psp2/kernel/sysmem.h>
#include <psp2/kernel/threadmgr.h>
#include <psp2/display.h>
#include <psp2/io/stat.h>
static int pvz2_profile_sample;
static unsigned pvz2_profile_draw_us, pvz2_profile_upload_us, pvz2_profile_uploads;
static unsigned pvz2_program_binds, pvz2_program_binds_skipped, pvz2_program_link_us;
static unsigned pvz2_matrix_uploads_skipped;
static unsigned pvz2_pair_hits, pvz2_pair_misses, pvz2_pair_bypasses;
/* Per-report draw load and skipped game GPU syncs (see glFinish_soloader). */
static unsigned pvz2_draws_window, pvz2_draws_max, pvz2_draw_frames;
static unsigned long pvz2_verts_window;
static unsigned pvz2_gl_finish_skipped, pvz2_gl_flush_skipped;
#ifndef USE_PVR_PSP2
static int pvz2_gl_sync_honored;
#endif
#ifndef USE_PVR_PSP2
static void shader_pairs_source_changed(GLuint shader);
#endif
void pvz2_gl_shader_stats(char *out, size_t size) {
    Pvz2ShaderCacheStats disk;
    pvz2_shader_cache_take_stats(&disk);
    unsigned frag_hits = 0, frag_misses = 0, frag_purged = 0;
    pvz2_fragment_cache_take_stats(&frag_hits, &frag_misses, &frag_purged);
    snprintf(out, size, "binds=%u redundant_skipped=%u link_us=%u mat4_skipped=%u pair_hit=%u miss=%u bypass=%u "
             "disk_hit=%u disk_miss=%u disk_rejected=%u disk_stored=%u disk_store_failed=%u sprite_uniform_skipped=%u "
             "frag_hit=%u frag_miss=%u frag_purged=%u",
             pvz2_program_binds, pvz2_program_binds_skipped, pvz2_program_link_us, pvz2_matrix_uploads_skipped,
             pvz2_pair_hits, pvz2_pair_misses, pvz2_pair_bypasses, disk.hits, disk.misses, disk.rejected,
             disk.stored, disk.store_failed, sprite_uniform_skipped, frag_hits, frag_misses, frag_purged);
    sprite_uniform_skipped = 0;
    pvz2_program_binds = pvz2_program_binds_skipped = pvz2_program_link_us = 0;
    pvz2_matrix_uploads_skipped = 0;
    pvz2_pair_hits = pvz2_pair_misses = pvz2_pair_bypasses = 0;
}
void pvz2_gl_profile_begin(unsigned frame) {
    sprite_uniforms_begin();
    pvz2_profile_sample = pvz2_logging_enabled && (frame % 60) == 0;
}
void pvz2_gl_profile_stats(unsigned *draw, unsigned *upload, unsigned *uploads) {
    *draw = pvz2_profile_draw_us / 5;
    *upload = pvz2_profile_upload_us;
    *uploads = pvz2_profile_uploads;
    pvz2_profile_draw_us = pvz2_profile_upload_us = pvz2_profile_uploads = 0;
}

#include <psp2/io/fcntl.h>

// Helpers for our handling of shaders
GLboolean skip_next_compile = GL_FALSE;
char next_shader_fname[256];
void load_shader(GLuint shader, const char * string, size_t length);

static const char k_gl_vendor[] = "Imagination Technologies";
static const char k_gl_renderer[] = "PowerVR SGX 543MP";
static const char k_gl_version[] = "OpenGL ES 2.0 build 1.10@2516585";
static const char k_glsl_version[] = "OpenGL ES GLSL ES 1.00";
static int g_gl_identity_logged = 0;
static int g_gl_real_identity_logged = 0;
static int g_gl_extensions_logged = 0;
static char g_sync_sentinel = 0;
static char g_gl_extensions_spoof[4096];

enum {
    SHADER_FLAG_EXT_STANDARD_DERIVATIVES = 1u << 0,
    SHADER_FLAG_EXT_SHADOW_SAMPLERS = 1u << 1,
    SHADER_FLAG_EXT_SHADER_FRAMEBUFFER_FETCH = 1u << 2,
    SHADER_FLAG_EXT_FRAG_DEPTH = 1u << 3,
    SHADER_FLAG_EXT_SHADER_TEXTURE_LOD = 1u << 4,
    SHADER_FLAG_ARB_SHADER_TEXTURE_LOD = 1u << 5,
    SHADER_FLAG_USES_DERIVATIVES = 1u << 6,
    SHADER_FLAG_USES_FRAG_DEPTH = 1u << 7,
    SHADER_FLAG_USES_TEXTURE_LOD = 1u << 8,
    SHADER_FLAG_USES_SHADOW_SAMPLER = 1u << 9,
    SHADER_FLAG_USES_FRAMEBUFFER_FETCH = 1u << 10,
};

typedef struct shader_diag_entry {
    GLuint shader;
    uint32_t flags;
    char stage[8];
    char sha1[48];
    char source_path[256];
    char preview[224];
    char *owned_source;
    size_t owned_source_len;
} shader_diag_entry;

#define SHADER_DIAG_CAP 512
static shader_diag_entry g_shader_diag[SHADER_DIAG_CAP];

#define PROGRAM_CACHE_CAP 32
#define PROGRAM_UNIFORM_CAP 192
#define PROGRAM_UNIFORM_NAME_CAP 64

typedef struct program_uniform_entry {
    GLint location;
    char name[PROGRAM_UNIFORM_NAME_CAP];
} program_uniform_entry;

typedef struct program_uniform_cache {
    GLuint program;
    int valid;
    int uniform_count;
    program_uniform_entry uniforms[PROGRAM_UNIFORM_CAP];
} program_uniform_cache;

static program_uniform_cache g_program_uniform_cache[PROGRAM_CACHE_CAP];
static program_uniform_cache *g_recent_uniform_cache;
static GLuint g_uniform_current_program = 0;

/* PvZ2Native's renderer workaround, adapted for VitaGL. PvZ2 caches a mat4
 * location per shader but sometimes uploads it while the other 2D program is
 * bound. Android assigns screenMatrix location 0 in both programs; VitaGL is
 * free to assign (and currently assigns) different locations. The engine also
 * occasionally produces Inf/NaN screen matrices. Keep the sole mat4 location
 * and last finite matrix per linked program so neither issue can erase a pass. */
#define MAT4_PROGRAM_STATE_CAP 64
typedef struct mat4_program_state {
    GLuint program;
    GLint sole_location;
    int location_cached;
    int have_last_finite;
    GLfloat last_finite[16];
    int have_upload;
    GLfloat last_upload[16];
} mat4_program_state;

static mat4_program_state g_mat4_program_state[MAT4_PROGRAM_STATE_CAP];
static mat4_program_state *g_recent_mat4_state;

/* GL program names can be reused; uniform locations and recovery matrices
 * belong to one linked executable, not to the numeric name forever. */
static void program_caches_invalidate(GLuint program) {
    if (!program) return;
    sprite_uniforms_invalidate(program);
    for (unsigned i = 0; i < MAT4_PROGRAM_STATE_CAP; ++i)
        if (g_mat4_program_state[i].program == program)
            memset(&g_mat4_program_state[i], 0, sizeof(g_mat4_program_state[i]));
    for (unsigned i = 0; i < PROGRAM_CACHE_CAP; ++i)
        if (g_program_uniform_cache[i].program == program)
            memset(&g_program_uniform_cache[i], 0, sizeof(g_program_uniform_cache[i]));
    g_recent_mat4_state = NULL;
    g_recent_uniform_cache = NULL;
}

static mat4_program_state *mat4_state_get(GLuint program) {
    if (program && g_recent_mat4_state && g_recent_mat4_state->program == program)
        return g_recent_mat4_state;
    mat4_program_state *free_slot = NULL;
    for (size_t i = 0; i < MAT4_PROGRAM_STATE_CAP; ++i) {
        if (g_mat4_program_state[i].program == program)
            return g_recent_mat4_state = &g_mat4_program_state[i];
        if (!free_slot && g_mat4_program_state[i].program == 0)
            free_slot = &g_mat4_program_state[i];
    }
    if (!free_slot)
        free_slot = &g_mat4_program_state[program % MAT4_PROGRAM_STATE_CAP];
    memset(free_slot, 0, sizeof(*free_slot));
    free_slot->program = program;
    free_slot->sole_location = -1;
    return g_recent_mat4_state = free_slot;
}

static GLint sole_mat4_location(GLuint program) {
    if (!program)
        return -1;

    mat4_program_state *state = mat4_state_get(program);
    if (state->location_cached)
        return state->sole_location;

    GLint count = 0;
    GLint found = -1;
    glGetProgramiv(program, GL_ACTIVE_UNIFORMS, &count);
    for (GLint i = 0; i < count; ++i) {
        char name[128] = {0};
        GLsizei length = 0;
        GLint size = 0;
        GLenum type = 0;
        glGetActiveUniform(program, (GLuint)i, (GLsizei)sizeof(name) - 1,
                           &length, &size, &type, name);
        if (type != GL_FLOAT_MAT4)
            continue;
        if (found != -1) {
            found = -1;
            break;
        }
        found = glGetUniformLocation(program, name);
    }
    state->sole_location = found;
    state->location_cached = 1;
    return found;
}

#ifndef MCSM_FAST_FINAL_RUNTIME
#define MCSM_FAST_FINAL_RUNTIME 1
#endif

#ifndef GL_ALREADY_SIGNALED
#define GL_ALREADY_SIGNALED 0x911A
#endif

#ifndef GL_RGBA8
#define GL_RGBA8 0x8058
#endif

#ifndef GL_ACTIVE_UNIFORMS
#define GL_ACTIVE_UNIFORMS 0x8B86
#endif

#ifndef GL_ACTIVE_UNIFORM_MAX_LENGTH
#define GL_ACTIVE_UNIFORM_MAX_LENGTH 0x8B87
#endif

#ifndef GL_RGB8
#define GL_RGB8 0x8051
#endif

#ifndef GL_SRGB8_ALPHA8
#define GL_SRGB8_ALPHA8 0x8C43
#endif

#ifndef GL_RGB565
#define GL_RGB565 0x8D62
#endif

#ifndef GL_RGBA4
#define GL_RGBA4 0x8056
#endif

#ifndef GL_RGB5_A1
#define GL_RGB5_A1 0x8057
#endif

#ifndef GL_ETC1_RGB8_OES
#define GL_ETC1_RGB8_OES 0x8D64
#endif

#ifndef GL_BGRA_EXT
#define GL_BGRA_EXT 0x80E1
#endif

static int has_extension_token(const char *extensions, const char *name) {
    const size_t name_len = strlen(name);
    const char *cur = extensions;

    if (!extensions || !name || name_len == 0) {
        return 0;
    }

    while ((cur = strstr(cur, name)) != NULL) {
        const int starts_at_token = (cur == extensions) || (cur[-1] == ' ');
        const int ends_at_token = (cur[name_len] == '\0') || (cur[name_len] == ' ');
        if (starts_at_token && ends_at_token) {
            return 1;
        }
        cur += name_len;
    }

    return 0;
}

static const char *get_augmented_extension_string(const char *extensions) {
    const char *base = extensions ? extensions : "";
    char augmented[512] = {0};

    if (!has_extension_token(base, "GL_EXT_discard_framebuffer")) {
        strncat(augmented, " GL_EXT_discard_framebuffer", sizeof(augmented) - strlen(augmented) - 1);
    }
    if (!has_extension_token(base, "GL_EXT_texture_format_BGRA8888")) {
        strncat(augmented, " GL_EXT_texture_format_BGRA8888", sizeof(augmented) - strlen(augmented) - 1);
    }
    if (!has_extension_token(base, "GL_IMG_texture_format_BGRA8888")) {
        strncat(augmented, " GL_IMG_texture_format_BGRA8888", sizeof(augmented) - strlen(augmented) - 1);
    }
    if (augmented[0] == '\0') {
        return base;
    }
    if (augmented[0] == ' ' && base[0] == '\0') {
        memmove(augmented, augmented + 1, strlen(augmented));
    }
    snprintf(g_gl_extensions_spoof,
             sizeof(g_gl_extensions_spoof),
             "%s%s%s",
             base,
             (base[0] != '\0' && augmented[0] != '\0') ? " " : "",
             augmented[0] == ' ' ? augmented + 1 : augmented);
    return g_gl_extensions_spoof;
}

static shader_diag_entry *get_shader_diag_entry(GLuint shader, int create) {
    shader_diag_entry *free_slot = NULL;

    for (size_t i = 0; i < SHADER_DIAG_CAP; ++i) {
        if (g_shader_diag[i].shader == shader) {
            return &g_shader_diag[i];
        }
        if (create && !free_slot && g_shader_diag[i].shader == 0) {
            free_slot = &g_shader_diag[i];
        }
    }

    if (!create) {
        return NULL;
    }

    if (!free_slot) {
        free_slot = &g_shader_diag[shader % SHADER_DIAG_CAP];
        if (free_slot->owned_source) {
            free(free_slot->owned_source);
            free_slot->owned_source = NULL;
            free_slot->owned_source_len = 0;
        }
    }

    memset(free_slot, 0, sizeof(*free_slot));
    free_slot->shader = shader;
    return free_slot;
}

static uint32_t analyze_shader_source_flags(const char *source) {
    uint32_t flags = 0;

    if (!source) {
        return 0;
    }

    if (strstr(source, "GL_OES_standard_derivatives")) {
        flags |= SHADER_FLAG_EXT_STANDARD_DERIVATIVES;
    }
    if (strstr(source, "GL_EXT_shadow_samplers")) {
        flags |= SHADER_FLAG_EXT_SHADOW_SAMPLERS;
    }
    if (strstr(source, "GL_EXT_shader_framebuffer_fetch")) {
        flags |= SHADER_FLAG_EXT_SHADER_FRAMEBUFFER_FETCH;
    }
    if (strstr(source, "GL_EXT_frag_depth")) {
        flags |= SHADER_FLAG_EXT_FRAG_DEPTH;
    }
    if (strstr(source, "GL_EXT_shader_texture_lod")) {
        flags |= SHADER_FLAG_EXT_SHADER_TEXTURE_LOD;
    }
    if (strstr(source, "GL_ARB_shader_texture_lod")) {
        flags |= SHADER_FLAG_ARB_SHADER_TEXTURE_LOD;
    }
    if (strstr(source, "dFdx") || strstr(source, "dFdy") || strstr(source, "fwidth")) {
        flags |= SHADER_FLAG_USES_DERIVATIVES;
    }
    if (strstr(source, "gl_FragDepth") || strstr(source, "gl_FragDepthEXT")) {
        flags |= SHADER_FLAG_USES_FRAG_DEPTH;
    }
    if (strstr(source, "texture2DLod") || strstr(source, "textureCubeLod") || strstr(source, "texture2DGrad")) {
        flags |= SHADER_FLAG_USES_TEXTURE_LOD;
    }
    if (strstr(source, "shadow2D") || strstr(source, "sampler2DShadow")) {
        flags |= SHADER_FLAG_USES_SHADOW_SAMPLER;
    }
    if (strstr(source, "gl_LastFragData")) {
        flags |= SHADER_FLAG_USES_FRAMEBUFFER_FETCH;
    }

    return flags;
}

static void build_shader_preview(const char *source, char *dst, size_t dst_size) {
    size_t out = 0;
    int prev_space = 1;

    if (!dst || dst_size == 0) {
        return;
    }

    dst[0] = '\0';
    if (!source) {
        return;
    }

    while (*source && out + 1 < dst_size) {
        const unsigned char ch = (unsigned char)*source++;
        if (ch == '\r' || ch == '\n' || ch == '\t') {
            if (!prev_space && out + 1 < dst_size) {
                dst[out++] = ' ';
                prev_space = 1;
            }
            continue;
        }

        if (ch == ' ') {
            if (!prev_space && out + 1 < dst_size) {
                dst[out++] = ' ';
                prev_space = 1;
            }
            continue;
        }

        dst[out++] = (char)ch;
        prev_space = 0;
    }

    if (out > 0 && dst[out - 1] == ' ') {
        out--;
    }
    dst[out] = '\0';
}

static size_t get_shader_source_part_length(const GLchar *part, const GLint *_length, int index) {
    if (!part) {
        return 0;
    }

    if (!_length || _length[index] < 0) {
        return strlen(part);
    }

    return (size_t)_length[index];
}

static int shader_file_diag_enabled(void) {
    static int initialized = 0;
    static int enabled = 0;
    if (!initialized) {
        initialized = 1;
        enabled = file_exists(DATA_PATH "shader_diag.txt") ||
                  file_exists(DATA_PATH "shader_diag.txt") ||
                  file_exists("ux0:/data/mcsm/shader_diag.txt");
    }
    return enabled;
}

static int gl_verbose_diag_enabled(void) {
    static int initialized = 0;
    static int enabled = 0;
    if (!initialized) {
        initialized = 1;
        enabled = file_exists(DATA_PATH "megadiag.txt") ||
                  file_exists(DATA_PATH "megadiag.txt") ||
                  file_exists("ux0:/data/mcsm/megadiag.txt") ||
                  file_exists(DATA_PATH "texdiag.txt") ||
                  file_exists(DATA_PATH "texdiag.txt") ||
                  file_exists("ux0:/data/mcsm/texdiag.txt");
    }
    return enabled;
}

static void track_shader_source(GLuint shader, const char *source, size_t length) {
    shader_diag_entry *entry;
    char *sha1 = NULL;

    if (!source || length == 0) {
        return;
    }

    entry = get_shader_diag_entry(shader, 1);
    if (!entry) {
        return;
    }

    if (entry->owned_source) {
        free(entry->owned_source);
        entry->owned_source = NULL;
        entry->owned_source_len = 0;
    }

    entry->owned_source = malloc(length + 1);
    if (entry->owned_source) {
        memcpy(entry->owned_source, source, length);
        entry->owned_source[length] = '\0';
        entry->owned_source_len = length;
    }

    entry->flags = analyze_shader_source_flags(source);
    build_shader_preview(source, entry->preview, sizeof(entry->preview));

    entry->sha1[0] = '\0';
    entry->source_path[0] = '\0';
    if (!shader_file_diag_enabled()) {
        return;
    }

    sha1 = str_sha1sum(source, length);
    if (sha1) {
        snprintf(entry->sha1, sizeof(entry->sha1), "%s", sha1);
        snprintf(entry->source_path, sizeof(entry->source_path), DATA_PATH "diag/shaders/%s.glsl", sha1);
        if (!file_exists(entry->source_path)) {
            file_mkpath(entry->source_path, 0777);
            file_save(entry->source_path, (const uint8_t *)source, length);
        }
        free(sha1);
    } else {
        entry->sha1[0] = '\0';
        entry->source_path[0] = '\0';
    }
}

static void log_shader_diag_context(GLuint shader, GLenum shader_type) {
    shader_diag_entry *entry = get_shader_diag_entry(shader, 0);

    if (!entry) {
        return;
    }

    snprintf(entry->stage, sizeof(entry->stage), "%s",
             (shader_type == GL_FRAGMENT_SHADER) ? "frag" :
             (shader_type == GL_VERTEX_SHADER) ? "vert" : "unknown");

    l_error("glCompileShader(%u) diag: stage=%s sha1=%s source=%s",
            shader,
            entry->stage[0] ? entry->stage : "unknown",
            entry->sha1[0] ? entry->sha1 : "(none)",
            entry->source_path[0] ? entry->source_path : "(unsaved)");

    l_error("glCompileShader(%u) features: ext_std_deriv=%u ext_shadow=%u ext_fb_fetch=%u ext_frag_depth=%u ext_tex_lod=%u arb_tex_lod=%u use_deriv=%u use_frag_depth=%u use_tex_lod=%u use_shadow=%u use_fb_fetch=%u",
            shader,
            (entry->flags & SHADER_FLAG_EXT_STANDARD_DERIVATIVES) ? 1U : 0U,
            (entry->flags & SHADER_FLAG_EXT_SHADOW_SAMPLERS) ? 1U : 0U,
            (entry->flags & SHADER_FLAG_EXT_SHADER_FRAMEBUFFER_FETCH) ? 1U : 0U,
            (entry->flags & SHADER_FLAG_EXT_FRAG_DEPTH) ? 1U : 0U,
            (entry->flags & SHADER_FLAG_EXT_SHADER_TEXTURE_LOD) ? 1U : 0U,
            (entry->flags & SHADER_FLAG_ARB_SHADER_TEXTURE_LOD) ? 1U : 0U,
            (entry->flags & SHADER_FLAG_USES_DERIVATIVES) ? 1U : 0U,
            (entry->flags & SHADER_FLAG_USES_FRAG_DEPTH) ? 1U : 0U,
            (entry->flags & SHADER_FLAG_USES_TEXTURE_LOD) ? 1U : 0U,
            (entry->flags & SHADER_FLAG_USES_SHADOW_SAMPLER) ? 1U : 0U,
            (entry->flags & SHADER_FLAG_USES_FRAMEBUFFER_FETCH) ? 1U : 0U);

    if (entry->preview[0] != '\0') {
        l_error("glCompileShader(%u) preview: %s", shader, entry->preview);
    }
}

static void log_relevant_extension_support(const char *extensions) {
    l_info("GL extensions: OES_mapbuffer=%d EXT_map_buffer_range=%d OES_depth_texture=%d OES_packed_depth_stencil=%d",
           has_extension_token(extensions, "GL_OES_mapbuffer"),
           has_extension_token(extensions, "GL_EXT_map_buffer_range"),
           has_extension_token(extensions, "GL_OES_depth_texture"),
           has_extension_token(extensions, "GL_OES_packed_depth_stencil"));
    l_info("GL extensions: OES_standard_derivatives=%d EXT_shadow_samplers=%d EXT_discard_framebuffer=%d EXT_texture_filter_anisotropic=%d",
           has_extension_token(extensions, "GL_OES_standard_derivatives"),
           has_extension_token(extensions, "GL_EXT_shadow_samplers"),
           has_extension_token(extensions, "GL_EXT_discard_framebuffer"),
           has_extension_token(extensions, "GL_EXT_texture_filter_anisotropic"));
    l_info("GL extensions: EXT_shader_framebuffer_fetch=%d EXT_frag_depth=%d EXT_shader_texture_lod=%d ARB_shader_texture_lod=%d",
           has_extension_token(extensions, "GL_EXT_shader_framebuffer_fetch"),
           has_extension_token(extensions, "GL_EXT_frag_depth"),
           has_extension_token(extensions, "GL_EXT_shader_texture_lod"),
           has_extension_token(extensions, "GL_ARB_shader_texture_lod"));
    l_info("GL extensions: PVRTC=%d ETC1=%d BGRA_EXT=%d BGRA_IMG=%d sRGB=%d",
           has_extension_token(extensions, "GL_IMG_texture_compression_pvrtc"),
           has_extension_token(extensions, "GL_OES_compressed_ETC1_RGB8_texture"),
           has_extension_token(extensions, "GL_EXT_texture_format_BGRA8888"),
           has_extension_token(extensions, "GL_IMG_texture_format_BGRA8888"),
           has_extension_token(extensions, "GL_EXT_sRGB"));
}

static void log_shader_compile_failure(GLuint shader) {
    GLint status = GL_TRUE;
    GLint shader_type = 0;
    GLint log_len = 0;
    GLsizei out_len = 0;
    char stack_log[512];
    char *log_buf = stack_log;

    glGetShaderiv(shader, GL_COMPILE_STATUS, &status);
    if (status == GL_TRUE) {
        return;
    }

    glGetShaderiv(shader, GL_SHADER_TYPE, &shader_type);
    glGetShaderiv(shader, GL_INFO_LOG_LENGTH, &log_len);

    if (log_len > (GLint)sizeof(stack_log)) {
        log_buf = malloc((size_t)log_len);
        if (!log_buf) {
            log_buf = stack_log;
            log_len = (GLint)sizeof(stack_log);
        }
    }

    if (log_len <= 0) {
        log_len = (GLint)sizeof(stack_log);
    }

    log_buf[0] = '\0';
    glGetShaderInfoLog(shader, log_len, &out_len, log_buf);
    l_error("glCompileShader(%u,type=0x%X) failed: %s",
            shader,
            (unsigned)shader_type,
            (out_len > 0 && log_buf[0] != '\0') ? log_buf : "(no info log)");
    log_shader_diag_context(shader, (GLenum)shader_type);

    if (log_buf != stack_log) {
        free(log_buf);
    }
}

static void log_shader_compile_runtime_state(GLuint shader, const char *phase, GLenum err_code) {
    EGLDisplay dpy = NULL;
    EGLContext ctx = NULL;
    EGLSurface draw = NULL;
    EGLSurface read = NULL;
    GLint source_len = 0;
    GLint shader_type = 0;
    shader_diag_entry *entry = get_shader_diag_entry(shader, 0);

#ifndef USE_PVR_PSP2
    mcsm_egl_get_current_state(&dpy, &ctx, &draw, &read);
#else
    dpy = eglGetCurrentDisplay();
    ctx = eglGetCurrentContext();
    draw = eglGetCurrentSurface(EGL_DRAW);
    read = eglGetCurrentSurface(EGL_READ);
#endif
    glGetShaderiv(shader, GL_SHADER_SOURCE_LENGTH, &source_len);
    glGetShaderiv(shader, GL_SHADER_TYPE, &shader_type);

    l_info("glCompileShader(%u) %s: tid=0x%X type=0x%X srcLen=%d ownedLen=%u egl_dpy=%p egl_ctx=%p draw=%p read=%p glerr=0x%X",
           shader,
           phase ? phase : "state",
           (unsigned)sceKernelGetThreadId(),
           (unsigned)shader_type,
           source_len,
           entry ? (unsigned)entry->owned_source_len : 0U,
           dpy,
           ctx,
           draw,
           read,
           (unsigned)err_code);
}

static void log_program_link_failure(GLuint program) {
    GLint status = GL_TRUE;
    GLint log_len = 0;
    GLsizei out_len = 0;
    char stack_log[512];
    char *log_buf = stack_log;

    glGetProgramiv(program, GL_LINK_STATUS, &status);
    if (status == GL_TRUE) {
        return;
    }

    glGetProgramiv(program, GL_INFO_LOG_LENGTH, &log_len);
    if (log_len > (GLint)sizeof(stack_log)) {
        log_buf = malloc((size_t)log_len);
        if (!log_buf) {
            log_buf = stack_log;
            log_len = (GLint)sizeof(stack_log);
        }
    }

    if (log_len <= 0) {
        log_len = (GLint)sizeof(stack_log);
    }

    log_buf[0] = '\0';
    glGetProgramInfoLog(program, log_len, &out_len, log_buf);
    l_error("glLinkProgram(%u) failed: %s",
            program,
            (out_len > 0 && log_buf[0] != '\0') ? log_buf : "(no info log)");

    if (log_buf != stack_log) {
        free(log_buf);
    }
}

static void normalize_uniform_name(const GLchar *src, char *dst, size_t dst_size) {
    if (!dst || dst_size == 0) {
        return;
    }
    dst[0] = '\0';
    if (!src) {
        return;
    }

    size_t len = strlen(src);
    if (len >= 3 && strcmp(src + len - 3, "[0]") == 0) {
        len -= 3;
    }
    if (len >= dst_size) {
        len = dst_size - 1;
    }
    memcpy(dst, src, len);
    dst[len] = '\0';
}

static program_uniform_cache *program_cache_get(GLuint program, int create) {
    program_uniform_cache *free_slot = NULL;

    if (program == 0) {
        return NULL;
    }
    if (g_recent_uniform_cache && g_recent_uniform_cache->program == program)
        return g_recent_uniform_cache;

    for (int i = 0; i < PROGRAM_CACHE_CAP; ++i) {
        if (g_program_uniform_cache[i].program == program) {
            return g_recent_uniform_cache = &g_program_uniform_cache[i];
        }
        if (create && !free_slot && g_program_uniform_cache[i].program == 0) {
            free_slot = &g_program_uniform_cache[i];
        }
    }

    if (!create) {
        return NULL;
    }
    if (!free_slot) {
        free_slot = &g_program_uniform_cache[program % PROGRAM_CACHE_CAP];
    }
    memset(free_slot, 0, sizeof(*free_slot));
    free_slot->program = program;
    return g_recent_uniform_cache = free_slot;
}

static void program_cache_add_uniform(GLuint program, const char *name, GLint location) {
    if (!name || name[0] == '\0' || location < 0) {
        return;
    }

    program_uniform_cache *cache = program_cache_get(program, 1);
    if (!cache) {
        return;
    }

    for (int i = 0; i < cache->uniform_count; ++i) {
        if (cache->uniforms[i].location == location ||
            strcmp(cache->uniforms[i].name, name) == 0) {
            cache->uniforms[i].location = location;
            return;
        }
    }

    if (cache->uniform_count >= PROGRAM_UNIFORM_CAP) {
        return;
    }

    program_uniform_entry *entry = &cache->uniforms[cache->uniform_count++];
    entry->location = location;
    snprintf(entry->name, sizeof(entry->name), "%s", name);
}

static const char *program_cache_name_for_location(GLuint program, GLint location) {
    program_uniform_cache *cache = program_cache_get(program, 0);
    if (!cache || !cache->valid || location < 0) {
        return NULL;
    }
    for (int i = 0; i < cache->uniform_count; ++i) {
        if (cache->uniforms[i].location == location) {
            return cache->uniforms[i].name;
        }
    }
    return NULL;
}

static GLint program_cache_location_for_name(GLuint program, const char *name) {
    program_uniform_cache *cache = program_cache_get(program, 0);
    if (!name || name[0] == '\0') {
        return -1;
    }
    if (cache && cache->valid) {
        for (int i = 0; i < cache->uniform_count; ++i) {
            if (strcmp(cache->uniforms[i].name, name) == 0) {
                return cache->uniforms[i].location;
            }
        }
    }

    GLint location = glGetUniformLocation(program, name);
    if (location >= 0) {
        program_cache_add_uniform(program, name, location);
    }
    return location;
}

static int parse_telltale_register_name(const char *name, int *bank_out, int *index_out) {
    if (!name || name[0] != 'U') {
        return 0;
    }

    char *end = NULL;
    long bank = strtol(name + 1, &end, 10);
    if (!end || *end != '_') {
        return 0;
    }
    long index = strtol(end + 1, &end, 10);
    if (!end || *end != '\0' || bank < 0 || bank > 999 || index < 0 || index > 4096) {
        return 0;
    }

    if (bank_out) {
        *bank_out = (int)bank;
    }
    if (index_out) {
        *index_out = (int)index;
    }
    return 1;
}

static void program_cache_refresh(GLuint program) {
    GLint link_status = GL_FALSE;
    GLint active_uniforms = 0;
    GLint max_name_len = 0;
    char name_buf[PROGRAM_UNIFORM_NAME_CAP];
    char norm_name[PROGRAM_UNIFORM_NAME_CAP];
    GLsizei out_len = 0;
    GLint size = 0;
    GLenum type = 0;

    program_uniform_cache *cache = program_cache_get(program, 1);
    if (!cache) {
        return;
    }

    cache->valid = 0;
    cache->uniform_count = 0;

    glGetProgramiv(program, GL_LINK_STATUS, &link_status);
    if (link_status != GL_TRUE) {
        return;
    }

    glGetProgramiv(program, GL_ACTIVE_UNIFORMS, &active_uniforms);
    glGetProgramiv(program, GL_ACTIVE_UNIFORM_MAX_LENGTH, &max_name_len);
    if (active_uniforms <= 0) {
        cache->valid = 1;
        return;
    }
    if (active_uniforms > PROGRAM_UNIFORM_CAP) {
        active_uniforms = PROGRAM_UNIFORM_CAP;
    }

    for (GLint i = 0; i < active_uniforms; ++i) {
        name_buf[0] = '\0';
        glGetActiveUniform(program,
                           (GLuint)i,
                           (GLsizei)sizeof(name_buf),
                           &out_len,
                           &size,
                           &type,
                           name_buf);
        normalize_uniform_name(name_buf, norm_name, sizeof(norm_name));
        if (norm_name[0] == '\0') {
            continue;
        }
        GLint location = glGetUniformLocation(program, norm_name);
        if (location >= 0) {
            program_cache_add_uniform(program, norm_name, location);
        }
    }

    cache->valid = 1;
    static unsigned s_logged = 0;
    if (s_logged++ < 64U || program == 19U) {
        l_info("glLinkProgram(%u): cached %d active uniforms (reported=%d maxName=%d)",
               program,
               cache->uniform_count,
               active_uniforms,
               max_name_len);
    }
}

GLint glGetUniformLocation_soloader(GLuint program, const GLchar *name) {
    if (!name) {
        static unsigned s_null_logged = 0;
        if (s_null_logged++ < 8U) {
            l_warn("glGetUniformLocation(%u, NULL) skipped", program);
        }
        return -1;
    }

    GLint location = glGetUniformLocation(program, name);
    if (location >= 0) {
        char norm_name[PROGRAM_UNIFORM_NAME_CAP];
        normalize_uniform_name(name, norm_name, sizeof(norm_name));
        program_cache_add_uniform(program, norm_name, location);
    }
    return location;
}

static int gl_uniform4fv_split_telltale(GLint location, GLsizei count, const GLfloat *value) {
    if (count <= 1 || location < 0 || !value) {
        return 0;
    }

    GLuint program = g_uniform_current_program;
    if (program == 0) {
        GLint queried = 0;
        glGetIntegerv(GL_CURRENT_PROGRAM, &queried);
        if (queried > 0) {
            program = (GLuint)queried;
        }
    }
    if (program == 0) {
        return 0;
    }

    const char *base_name = program_cache_name_for_location(program, location);
    int bank = 0;
    int base_index = 0;
    if (!parse_telltale_register_name(base_name, &bank, &base_index)) {
        return 0;
    }

    GLint element_locations[64];
    if (count > (GLsizei)(sizeof(element_locations) / sizeof(element_locations[0]))) {
        return 0;
    }

    for (GLsizei i = 0; i < count; ++i) {
        char element_name[PROGRAM_UNIFORM_NAME_CAP];
        snprintf(element_name, sizeof(element_name), "U%d_%d", bank, base_index + (int)i);
        GLint element_location = program_cache_location_for_name(program, element_name);
        if (element_location < 0) {
            static unsigned s_missing_logged = 0;
            if (s_missing_logged++ < 16U) {
                l_info("glUniform4fv split fallback program=%u base=%s missing=%s count=%d",
                       program,
                       base_name,
                       element_name,
                       count);
            }
            return 0;
        }
        element_locations[i] = element_location;
    }

    for (GLsizei i = 0; i < count; ++i) {
        glUniform4fv(element_locations[i], 1, value + ((size_t)i * 4U));
    }

    static unsigned s_logged = 0;
    if (s_logged++ < 16U) {
        l_info("glUniform4fv split program=%u base=%s loc=%d count=%d uploaded=%d",
               program,
               base_name,
               location,
               count,
               count);
    }
    return 1;
}

static int resolve_tex_storage_format(GLenum internalformat, GLenum *format_out, GLenum *type_out) {
    GLenum format = 0;
    GLenum type = GL_UNSIGNED_BYTE;

    switch (internalformat) {
        case GL_RGBA:
        case GL_RGBA8:
        case GL_SRGB8_ALPHA8:
            format = GL_RGBA;
            type = GL_UNSIGNED_BYTE;
            break;
        case GL_RGB:
        case GL_RGB8:
            format = GL_RGB;
            type = GL_UNSIGNED_BYTE;
            break;
        case GL_RGB565:
            format = GL_RGB;
            type = GL_UNSIGNED_SHORT_5_6_5;
            break;
        case GL_RGBA4:
            format = GL_RGBA;
            type = GL_UNSIGNED_SHORT_4_4_4_4;
            break;
        case GL_RGB5_A1:
            format = GL_RGBA;
            type = GL_UNSIGNED_SHORT_5_5_5_1;
            break;
        case GL_ALPHA:
            format = GL_ALPHA;
            type = GL_UNSIGNED_BYTE;
            break;
        case GL_LUMINANCE:
            format = GL_LUMINANCE;
            type = GL_UNSIGNED_BYTE;
            break;
        case GL_LUMINANCE_ALPHA:
            format = GL_LUMINANCE_ALPHA;
            type = GL_UNSIGNED_BYTE;
            break;
        default:
            return 0;
    }

    if (format_out) {
        *format_out = format;
    }
    if (type_out) {
        *type_out = type;
    }
    return 1;
}

/* Loading-screen-during-scene-loads state (set by patch.c SceneOpen hook). */
int g_scene_loading = 0;
static int g_loadscreen_ready = 0;

/* Per-frame draw stats for dip profiling; reset each gl_swap (see DIP-RENDER). */
unsigned int g_frame_draw_calls = 0;
unsigned long g_frame_draw_verts = 0;

/* LOADING SCREEN DURING SCENE LOADS (2026-06-29): the engine loads a scene's
 * textures synchronously on the GL-context thread, so drive an animated loading
 * screen from the upload path instead of letting the display freeze. */
void mcsm_scene_load_tick(void) {
    if (!g_scene_loading || !(g_loadscreen_ready || loading_screen_is_ready())) {
        return;
    }
    static uint64_t last_us = 0;
    uint64_t now = sceKernelGetSystemTimeWide();
    if (last_us && (now - last_us) < 110000ULL) { /* ~9 fps overlay */
        return;
    }
    last_us = now;
    loading_screen_render();
}

#ifndef USE_PVR_PSP2
void gl_preload() {
    // vitaGL's startShaderCompiler() (called during vglInit) looks for the
    // shader compiler module at ur0:data/external/libshacccg.suprx but the
    // file lives at ur0:/data/libshacccg.suprx (no external/ folder).  If
    // vitaGL's internal call fails, it sets compiler_initialized=false and
    // glCompileShader silently returns failure for EVERY shader (even trivial
    // fallbacks).  Copy the file to where vitaGL expects it before vglInit
    // so the driver's own init path works and sets the flag correctly.
    if (file_exists("ur0:/data/libshacccg.suprx")
        && !file_exists("ur0:/data/external/libshacccg.suprx")) {
        // Create the external dir and copy the compiler module
        sceIoMkdir("ur0:/data/external", 0777);
        int rc = file_copy("ur0:/data/libshacccg.suprx",
                           "ur0:/data/external/libshacccg.suprx");
        l_info("copy libshacccg.suprx -> ur0:/data/external/ -> %d (%s)",
               rc, rc == 0 ? "OK" : "FAIL");
    } else if (!file_exists("ur0:/data/libshacccg.suprx")
               && !file_exists("ur0:/data/external/libshacccg.suprx")) {
        fatal_error("Error: libshacccg.suprx is not installed. "
                    "Google \"ShaRKBR33D\" for quick installation.");
    }

#ifdef USE_GLSL_SHADERS
    vglSetSemanticBindingMode(VGL_MODE_POSTPONED);
#endif
}

/* ---- Render-scale (opt-in via ux0:data/pvz2/fb_override.txt = "WxH") --------
 * Render the game into a low-res FBO and bilinear-upscale it to the native
 * 960x544 display on present. Fewer fragment-shaded pixels => higher fps on this
 * fragment-bound 3D engine, while the picture stays native/fullscreen.
 * SAFE BY DEFAULT: with no override file the game's render res == native, so this
 * stays inactive and rendering goes straight to the display (the working path).
 * TUNABLE with no rebuild: edit fb_override.txt (e.g. 640x363, 576x326, 480x272). */
#define RS_NATIVE_W 960
#define RS_NATIVE_H 544
static GLboolean g_rs_active = GL_FALSE;
static GLuint g_rs_fbo = 0, g_rs_color = 0, g_rs_depth = 0;
static int g_rs_w = 0, g_rs_h = 0;

/* ---- DYNAMIC RESOLUTION (adaptive render-scale) ------------------------------
 * The render FBO stays at its fixed MAX size (g_rs_w x g_rs_h) so the game never
 * has to re-query its resolution. When the GPU can't hold the frame budget we
 * render the MAIN pass into a smaller sub-rect of that FBO (by scaling the game's
 * viewport/scissor) and blit only the used sub-rect up to native — fewer shaded
 * pixels => higher fps; we recover resolution when there's headroom. ONLY the
 * main target (FB0 -> g_rs_fbo) is scaled; intermediate render targets (shadow
 * maps, post-process) keep their own sizes. Uniform scaling preserves UI layout
 * (it renders proportionally smaller, then the blit scales it back).
 * Control: no_dynres.txt (off), dynres_floor.txt = 40..100 (min % of max res). */
static int      g_dynres_enabled = -1;
static float    g_dynres_scale   = 1.0f;   /* TARGET scale (adjusted each frame in gl_swap) */
static float    g_dynres_applied = 1.0f;   /* scale actually IN USE this frame (committed at the full-screen pass, so 3D+UI in one frame share one scale) */
static float    g_dynres_floor   = 0.55f;
static int      g_rendering_to_main = 1;   /* is the bound draw FBO the main target? */
static uint64_t g_dynres_last_present_us = 0;
static uint64_t g_dynres_ema_us = 0;       /* smoothed present-to-present frame period (GPU-inclusive) */
/* The ACTUAL pixel dims the game last rendered its full-screen main pass into.
 * The blit MUST read exactly this (not a recomputed value) — the game doesn't set
 * glViewport every frame, so if the blit rect and the rendered rect ever disagree
 * the image visibly zooms in/out. Updated only when the game sets its full-screen
 * viewport; stays put (matching the unchanged GL viewport) otherwise. */
static int      g_blit_w = 0, g_blit_h = 0;

/* ---- COMPOSITE-TO-SCREEN DIAGNOSTIC ------------------------------------------
 * PvZ2 renders its scene into an FBO (color=tex3) then composites that texture to
 * FB0 (the display) with prog=5, count=6 quads. VDUMP proved the composite draws
 * carry a DEGENERATE projection matrix (col0/col1 scale == 0 -> every vertex
 * collapses to the origin -> screen stays black), while the scene draws into the
 * FBO get a correct 2/dim ortho. The scene's first composite vertex is pixel (0,0)
 * and the scene uses pixel-space coords + a 2/dim ortho, so the composite quads are
 * pixel-space too and just need ortho(0,960,0,544). We detect an FB0 draw whose
 * bound mat4 is degenerate and re-upload a correct screen ortho to the same uniform
 * location before the draw. This rewrite is not part of PvZ2Native and is now
 * opt-in so the default renderer follows the upstream GL contract. Enable only
 * for comparison with ux0:data/pvz2/comp_on.txt. */
static float    g_last_mat4[16];           /* last mat4 the game uploaded (count==1) */
static GLint    g_last_mat4_loc  = -1;      /* its uniform location */
static int      g_last_mat4_have = 0;
static float    g_comp_mat4[16];            /* snapshot of the composite draw's matrix (diag) */
static GLint    g_comp_src_tex   = -1;      /* texture sampled by the composite draw (diag) */
static int      g_comp_prog      = -1;
static int      g_comp_fix_enable = -1;     /* -1 unread, 0 off, 1 on */
static GLuint   g_readback_fbo   = 0;       /* scratch FBO for texture readback (diag) */

/* attribute 0 (vertex position) client-array state, captured in
 * glVertexAttribPointer_soloader — used to measure the composite quad's real pixel
 * extent so the repaired ortho fills the screen exactly (regardless of whether the
 * quad is 768- or 960-wide). */
static const void *g_attr0_ptr    = NULL;
static GLsizei     g_attr0_stride = 0;
static GLenum      g_attr0_type   = 0;
static GLint       g_attr0_size   = 0;
static GLint       g_attr0_arraybuf = -1;
static float       g_comp_extent_x = 0, g_comp_extent_y = 0;  /* diag: measured quad max */

static int comp_fix_enabled(void) {
    if (g_comp_fix_enable < 0) {
        FILE *f = fopen(DATA_PATH "comp_on.txt", "r");
        g_comp_fix_enable = f ? 1 : 0; if (f) fclose(f);
    }
    return g_comp_fix_enable;
}

/* A mat4 is "degenerate" for our purposes if its X or Y scale (column-major m00 /
 * m11) is ~0 -> it maps all geometry to a line/point. */
static int mat4_is_degenerate(const float *m) {
    float ax = m[0] < 0 ? -m[0] : m[0];
    float ay = m[5] < 0 ? -m[5] : m[5];
    return (ax < 1e-6f && ay < 1e-6f);
}

/* Build a column-major ortho(minx,maxx,miny,maxy) that maps the quad to the full
 * screen. Y is FLIPPED (maps [miny,maxy] -> [+1,-1]) because the composite samples
 * an FBO texture and draws to FB0, which vitaGL flips again on present — one extra
 * flip vs the scene-into-FBO path, so without this the image is upside-down. */
static void ortho_flip(float *m, float minx, float maxx, float miny, float maxy) {
    float w = maxx - minx, h = maxy - miny;
    if (w < 1.0f) w = 1.0f;
    if (h < 1.0f) h = 1.0f;
    for (int i = 0; i < 16; i++) m[i] = 0.0f;
    m[0]  =  2.0f / w;
    m[5]  = -2.0f / h;                   /* Y flip */
    m[10] =  1.0f;
    m[12] = -(maxx + minx) / w;          /* = -1 when minx==0 */
    m[13] =  (maxy + miny) / h;          /* = +1 when miny==0 */
    m[15] =  1.0f;
}

/* Measure the composite quad's pixel extent from attr-0 client verts. Returns 1 and
 * fills min/max on success; 0 if the data isn't a readable client-side float array
 * (caller then falls back to the native screen size). */
static int composite_measure_extent(GLint first, GLsizei count,
                                     float *minx, float *maxx, float *miny, float *maxy) {
    if (g_attr0_arraybuf != 0 || g_attr0_ptr == NULL) return 0;   /* VBO or unknown -> bail */
    if (g_attr0_type != GL_FLOAT || g_attr0_size < 2) return 0;
    if (count <= 0 || count > 64) return 0;
    GLsizei stride = g_attr0_stride ? g_attr0_stride : (GLsizei)(g_attr0_size * 4);
    const unsigned char *base = (const unsigned char *)g_attr0_ptr;
    float lo_x = 1e30f, hi_x = -1e30f, lo_y = 1e30f, hi_y = -1e30f;
    for (GLsizei i = 0; i < count; i++) {
        const float *v = (const float *)(base + (GLsizei)(first + i) * stride);
        float x = v[0], y = v[1];
        /* reject nan/inf/garbage */
        if (!(x == x) || !(y == y)) return 0;
        if (x < -1e6f || x > 1e6f || y < -1e6f || y > 1e6f) return 0;
        if (x < lo_x) lo_x = x; if (x > hi_x) hi_x = x;
        if (y < lo_y) lo_y = y; if (y > hi_y) hi_y = y;
    }
    if (hi_x - lo_x < 1.0f || hi_y - lo_y < 1.0f) return 0;   /* degenerate quad */
    *minx = lo_x; *maxx = hi_x; *miny = lo_y; *maxy = hi_y;
    return 1;
}

static int dynres_enabled(void) {
    if (g_dynres_enabled < 0) {
        FILE *f = fopen(DATA_PATH "no_dynres.txt", "r");
        g_dynres_enabled = f ? 0 : 1; if (f) fclose(f);
        FILE *ff = fopen(DATA_PATH "dynres_floor.txt", "r");
        if (ff) { int v = 0; if (fscanf(ff, "%d", &v) == 1 && v >= 40 && v <= 100) g_dynres_floor = (float)v / 100.0f; fclose(ff); }
    }
    return g_dynres_enabled;
}

static void rs_init(int w, int h) {
    glGenTextures(1, &g_rs_color);
    glBindTexture(GL_TEXTURE_2D, g_rs_color);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, w, h, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);

    glGenRenderbuffers(1, &g_rs_depth);
    glBindRenderbuffer(GL_RENDERBUFFER, g_rs_depth);
    glRenderbufferStorage(GL_RENDERBUFFER, GL_DEPTH24_STENCIL8, w, h);

    glGenFramebuffers(1, &g_rs_fbo);
    glBindFramebuffer(GL_FRAMEBUFFER, g_rs_fbo);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, g_rs_color, 0);
    glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, GL_RENDERBUFFER, g_rs_depth);
    glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_STENCIL_ATTACHMENT, GL_RENDERBUFFER, g_rs_depth);

    GLenum st = glCheckFramebufferStatus(GL_FRAMEBUFFER);
    if (st == GL_FRAMEBUFFER_COMPLETE) {
        g_rs_active = GL_TRUE; g_rs_w = w; g_rs_h = h;
        l_info("render-scale ACTIVE: game renders %dx%d -> upscaled to %dx%d native", w, h, RS_NATIVE_W, RS_NATIVE_H);
        /* leave g_rs_fbo bound: the game's first frame renders straight into it */
    } else {
        l_warn("render-scale FBO incomplete (status=0x%X) -> rendering native instead", (unsigned)st);
        glBindFramebuffer(GL_FRAMEBUFFER, 0);
    }
}

/* Redirect the game's "bind the screen" (FB 0) to the low-res FBO while render-
 * scale is active. gl_swap binds the REAL FB 0 directly (it calls vitaGL, not
 * this wrapper) for the upscale blit + present. */
void glBindFramebuffer_soloader(GLenum target, GLuint framebuffer) {
    GLuint req = framebuffer;
    /* [PvZ2 FBTRACE] Does the game EVER bind FB0 (the screen)? If it never binds 0,
     * the render-scale FB0->g_rs_fbo redirect never fires and g_rs_fbo stays black
     * -> nothing composites to the display. Log the full bind sequence + every FB0
     * bind so we can see the game's real present model. */
    {
        static unsigned s_all = 0, s_zero = 0;
        if (framebuffer == 0 && s_zero++ < 30)
            l_info("[PvZ2 FBTRACE] *** game binds FB0 (screen) *** target=0x%X -> redirect to rs_fbo=%u (rs_active=%d)", (unsigned)target, (unsigned)g_rs_fbo, g_rs_active);
        else if (s_all++ < 60)
            l_info("[PvZ2 FBTRACE] bind target=0x%X fb=%u (rs_fbo=%u)", (unsigned)target, (unsigned)framebuffer, (unsigned)g_rs_fbo);
    }
    if (g_rs_active && framebuffer == 0) framebuffer = g_rs_fbo;
    /* Track whether the game is drawing to the MAIN target so dynamic-res only
     * scales main-pass viewports, never intermediate render targets. */
    if (target == GL_FRAMEBUFFER || target == GL_DRAW_FRAMEBUFFER)
        g_rendering_to_main = (framebuffer == g_rs_fbo);
    { static unsigned s_capb = 0;   /* DIAG: FBO bind sequence during a heavy dynres moment */
      if (g_dynres_applied < 0.90f && s_capb < 60U) { s_capb++;
          l_info("DRCAP fb: target=0x%X req=%u -> %u main=%d (rs_fbo=%u)", (unsigned)target, (unsigned)req, (unsigned)framebuffer, g_rendering_to_main, (unsigned)g_rs_fbo); } }
    glBindFramebuffer(target, framebuffer);
}

/* Passthrough: the game already renders at the FBO's resolution (its viewport is
 * its own override res, which equals the FBO), so no scaling is needed. Kept as
 * wrappers in case scaling is needed later. */
void glViewport_soloader(GLint x, GLint y, GLsizei width, GLsizei height) {
    /* [PvZ2 VP] What resolution does the game actually render at? If it sets
     * 960x544 (the onSurfaceChanged size) but we render into a 640x363 FBO, the
     * content maps outside the FBO -> black. Log the first viewports + main-target
     * flag unconditionally to settle the resolution-mismatch question. */
    { static unsigned s_vp = 0;
      if (s_vp++ < 40U)
          l_info("[PvZ2 VP] glViewport(%d,%d %dx%d) main=%d rs_active=%d dynres=%.2f",
                 (int)x,(int)y,(int)width,(int)height, g_rendering_to_main, g_rs_active, g_dynres_applied); }
    /* DIAG capture: during a dynres-active heavy moment, log the raw per-pass
     * sequence so we can see which FBO/viewport the expensive 3D actually uses. */
    { static unsigned s_cap = 0;
      if (g_dynres_applied < 0.90f && s_cap < 120U) { s_cap++;
          l_info("DRCAP vp: %d,%d %dx%d main=%d applied=%.2f", (int)x,(int)y,(int)width,(int)height, g_rendering_to_main, g_dynres_applied); } }
    /* Scale EVERY main-target viewport by the committed frame scale (g_dynres_applied,
     * set once per frame in gl_swap). The whole frame — 3D, pillarbox, UI — renders
     * uniformly into the (0,0, rs*scale) sub-rect, which present blits back to native. */
    if (g_rs_active && g_rendering_to_main && g_dynres_applied < 0.999f && dynres_enabled()) {
        x = (GLint)(x * g_dynres_applied);             y = (GLint)(y * g_dynres_applied);
        width  = (GLsizei)(width  * g_dynres_applied); height = (GLsizei)(height * g_dynres_applied);
    }
    glViewport(x, y, width, height);
}

void glScissor_soloader(GLint x, GLint y, GLsizei width, GLsizei height) {
    if (g_rs_active && g_rendering_to_main && g_dynres_applied < 0.999f && dynres_enabled()) {
        x = (GLint)(x * g_dynres_applied);         y = (GLint)(y * g_dynres_applied);
        width = (GLsizei)(width * g_dynres_applied); height = (GLsizei)(height * g_dynres_applied);
    }
    glScissor(x, y, width, height);
}

/* Passthrough — the game's real clear color is honored. Logged a few times so we
 * can tell a genuinely-black clear apart from a missing-draw black. */
void glClearColor_soloader(GLfloat r, GLfloat g, GLfloat b, GLfloat a) {
    { static int n = 0; if (n++ < 8) l_warn("[CLR] glClearColor(%.2f,%.2f,%.2f,%.2f)", r, g, b, a); }
    glClearColor(r, g, b, a);
}

/* Fixed cadence from the first frame, with no runtime override or file I/O. */
unsigned pvz2_present_budget_us(void) { return PVZ2_FRAME_BUDGET_US; }

/* Clip before calling vitaGL: negative scissor origins can retain the original
 * width in its region conversion, stretching the rectangle at screen edges. */
static void controller_cursor_rect(int x, int y, int width, int height) {
    int right = x + width, top = y + height;
    if (x < 0) x = 0;
    if (y < 0) y = 0;
    if (right > 960) right = 960;
    if (top > 544) top = 544;
    if (right <= x || top <= y) return;
    glScissor(x, y, right - x, top - y);
    glClear(GL_COLOR_BUFFER_BIT);
}

/* Cursor uses only scissored color clears: no textures, shader compilation,
 * dynamic vertex buffers or resource uploads. Restore all touched GL state. */
static void controller_draw_cursor(void) {
    int x, y;
    if (!pvz2_controller_cursor(&x, &y)) return;
    GLint box[4], fbo; GLfloat color[4]; GLboolean mask[4];
    GLboolean scissor = glIsEnabled(GL_SCISSOR_TEST);
    glGetIntegerv(GL_FRAMEBUFFER_BINDING, &fbo);
    glGetIntegerv(GL_SCISSOR_BOX, box);
    glGetFloatv(GL_COLOR_CLEAR_VALUE, color);
    glGetBooleanv(GL_COLOR_WRITEMASK, mask);
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    glEnable(GL_SCISSOR_TEST); glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
    y = 543 - y;
    glClearColor(0.03f, 0.08f, 0.03f, 1);
    controller_cursor_rect(x-9, y-3, 19, 7);
    controller_cursor_rect(x-3, y-9, 7, 19);
    glClearColor(0.75f, 1, 0.3f, 1);
    controller_cursor_rect(x-7, y-1, 15, 3);
    controller_cursor_rect(x-1, y-7, 3, 15);
    glBindFramebuffer(GL_FRAMEBUFFER, fbo);
    glScissor(box[0], box[1], box[2], box[3]);
    glClearColor(color[0], color[1], color[2], color[3]);
    glColorMask(mask[0], mask[1], mask[2], mask[3]);
    if (!scissor) glDisable(GL_SCISSOR_TEST);
}

static void pvz2_initialize_vitagl(int ram_reserve_mb) {
    /* This return value means RESOLUTION FALLBACK, not initialization success.
     * Verified in the linked vglInitWithCustomSizes implementation: normal
     * 960x544 initialization returns GL_FALSE after setting up the context. */
    GLboolean fallback = vglInitExtended(0, RS_NATIVE_W, RS_NATIVE_H,
        ram_reserve_mb * 1024 * 1024, SCE_GXM_MULTISAMPLE_NONE);
    extern SceGxmContext *gxm_context;
    extern void *gxm_color_surfaces_addr[];
    if (!gxm_context || !gxm_color_surfaces_addr[0] || !gxm_color_surfaces_addr[1])
        fatal_error("Graphics resources could not be created.\nClose other apps and reboot your Vita.\n\nKeep ux0:data/pvz2/userdata/loader.log for support.");
    pvz2_dialog_graphics_ready();
    telemetry_log("GPU", "graphics resources ready; resolution_fallback=%u", (unsigned)fallback);
}

#ifndef PVZ2_SHADER_TOOLCHAIN_ID
#define PVZ2_SHADER_TOOLCHAIN_ID "unknown-toolchain"
#endif
#define PVZ2_SHADER_COMPILER_OPTIONS "shark O2 fastmath fastprecision fastint"

/* A serialized vitaGL shader is [u32 matrix count][u32 parameter index]...
 * followed by the GXP program. Check the GXP before glShaderBinary registers
 * it with the shader patcher: complete, self-consistent, of the expected stage,
 * with in-range matrix indices and no uniform-buffer parameters (whose block
 * descriptions a binary load does not restore). */
static int pvz2_gxp_blob_ok(const void *blob, size_t len, int fragment) {
    if (!blob || len < 4u + 32u || ((uintptr_t)blob & 3u)) return 0;
    uint32_t matrices;
    memcpy(&matrices, blob, sizeof(matrices));
    if (matrices > 256u || 4u + 4u * (size_t)matrices + 32u > len) return 0;
    const uint8_t *gxp = (const uint8_t *)blob + 4u + 4u * (size_t)matrices;
    const size_t gxp_len = len - 4u - 4u * (size_t)matrices;
    uint32_t declared;
    memcpy(&declared, gxp + 8, sizeof(declared));
    if (memcmp(gxp, "GXP", 4) || declared != gxp_len) return 0;
    const SceGxmProgram *program = (const SceGxmProgram *)gxp;
    if (sceGxmProgramCheck(program) != 0 || sceGxmProgramGetSize(program) != gxp_len ||
        sceGxmProgramGetType(program) != (fragment ? SCE_GXM_FRAGMENT_PROGRAM : SCE_GXM_VERTEX_PROGRAM))
        return 0;
    const unsigned count = sceGxmProgramGetParameterCount(program);
    for (uint32_t i = 0; i < matrices; ++i) {
        uint32_t index;
        memcpy(&index, (const uint8_t *)blob + 4u + 4u * i, sizeof(index));
        if (index >= count) return 0;
    }
    for (unsigned i = 0; i < count; ++i) {
        const SceGxmProgramParameter *param = sceGxmProgramGetParameter(program, i);
        if (!param || sceGxmProgramParameterGetCategory(param) == SCE_GXM_PARAMETER_CATEGORY_UNIFORM_BUFFER)
            return 0;
    }
    return 1;
}

/* Compiled pairs persist under DATA_PATH "shader_cache/<build key>".
 * The key changes with the vitaGL/vitaShaRK libraries, compiler options and
 * the installed system compiler module, so stale binaries are never loaded. */
static void pvz2_configure_shader_cache(const char *compiler_path) {
    if (file_exists(DATA_PATH "no_shader_cache.txt")) {
        telemetry_log("GPU", "persistent shader cache disabled by no_shader_cache.txt");
        return;
    }
    SceIoStat st;
    memset(&st, 0, sizeof(st));
    sceIoGetstat(compiler_path, &st);
    char identity[192];
    snprintf(identity, sizeof(identity), "%s|%s|shacccg=%lld",
             PVZ2_SHADER_TOOLCHAIN_ID, PVZ2_SHADER_COMPILER_OPTIONS, (long long)st.st_size);
    const uint64_t key = pvz2_shader_cache_hash(0, identity, strlen(identity));
    pvz2_shader_cache_configure(DATA_PATH "shader_cache", key, pvz2_gxp_blob_ok);
    telemetry_log("GPU", "persistent shader cache %016llx (%s)", (unsigned long long)key, identity);
}

/* vitaGL's circular pool holds per-draw client-array vertices and indices,
 * one slice per display buffer. Once a frame overruns its slice, EVERY later
 * draw in that frame takes a locked heap allocation that the garbage collector
 * frees afterwards: the cost lands exactly on the busiest frames (big waves,
 * plant food particles). vitaGL indexes client arrays from vertex 0 up to the
 * highest index, so a frame can need far more than its visible geometry.
 * RC30 shrank the pool to 12MB (4MB a frame) to leave RAM for textures; with
 * ETC1 and A8 art now native that RAM is no longer needed, so this is back to
 * vitaGL's 32MB default (about 10.7MB a frame), as RC29 shipped.
 * The FRAME report's vtx_peak and vtx_over show whether the slice is enough. */
#define PVZ2_VERTEX_POOL_BYTES (32u * 1024u * 1024u)
extern uint8_t *circular_data_pool[];          /* vitaGL (vgl.c) */
extern uint8_t *circular_data_pool_ptr[];
extern int vgl_circular_idx;
extern uint32_t circular_data_pool_size;
extern uint8_t gxm_display_buffer_count;       /* vitaGL (gxm.c) */
static uint32_t pvz2_vertex_peak, pvz2_vertex_overruns;
static unsigned pvz2_large_full, pvz2_large_halved;   /* texture_reduce_dimensions */
static unsigned pvz2_tex16_native;   /* native 16-bit images, glTexImage2D_pvz2_impl */

/* Called just before vglSwapBuffers, which starts the next frame's slice. */
static void pvz2_vertex_pool_sample(void) {
    const uint8_t *base = circular_data_pool[vgl_circular_idx];
    if (!base || !gxm_display_buffer_count) return;
    const uint32_t used = (uint32_t)(circular_data_pool_ptr[vgl_circular_idx] - base);
    if (used > pvz2_vertex_peak) pvz2_vertex_peak = used;
    if (used > circular_data_pool_size / gxm_display_buffer_count) ++pvz2_vertex_overruns;
}

void pvz2_gl_memory_stats(char *out, size_t size) {
    const unsigned frames = pvz2_draw_frames ? pvz2_draw_frames : 1u;
    snprintf(out, size, "vtx_peak=%uKiB vtx_over=%u big_rgba_full=%u big_rgba_half=%u tex16=%u "
             "draws_avg=%u draws_max=%u verts_avg=%lu finish_skip=%u flush_skip=%u",
             (unsigned)(pvz2_vertex_peak / 1024u), (unsigned)pvz2_vertex_overruns,
             pvz2_large_full, pvz2_large_halved, pvz2_tex16_native,
             pvz2_draws_window / frames, pvz2_draws_max, pvz2_verts_window / frames,
             pvz2_gl_finish_skipped, pvz2_gl_flush_skipped);
    pvz2_vertex_peak = 0;
    pvz2_vertex_overruns = 0;
    pvz2_draws_window = pvz2_draws_max = pvz2_draw_frames = 0;
    pvz2_verts_window = 0;
    pvz2_gl_finish_skipped = pvz2_gl_flush_skipped = 0;
}

void gl_init() {
    /* Idempotent: PvZ2's Java GLSurfaceView owns EGL on Android, so the engine
     * calls GL blindly WITHOUT ever calling eglInitialize — main.c therefore
     * brings vitaGL up explicitly before the engine runs. If the engine (or SDL)
     * later does call eglInitialize->gl_init, this guard makes it a no-op. */
    static int s_gl_inited = 0;
    if (s_gl_inited) { l_info("gl_init: already initialized — skipping"); return; }
    s_gl_inited = 1;
    /* The game renders at its (override) resolution into a matching FBO; the FBO is
     * then upscaled to the native 960x544 display. DPI is scaled with the res
     * (java.c) so UI lays out at native proportions. The display surface is native. */
    const int render_w = mcsm_get_framebuffer_width();
    const int render_h = mcsm_get_framebuffer_height();
    l_info("gl_init render=%dx%d display=%dx%d", render_w, render_h, RS_NATIVE_W, RS_NATIVE_H);
    /* The vitaGL display surface is ALWAYS native; render-scale (if any) upscales
     * the game's low-res FBO into it on present. */
    /* MCSM (2026-06-30 / 2026-07-03): vglInitExtended(...,ram_threshold,...)
     * makes vitaGL allocate (free_user - ram_threshold) as its RAM texture
     * pool and reserve `ram_threshold` for the engine's mmap pools. At 180MB
     * with a tight budget the RAM pool came out to 0 bytes (device log:
     * `VGLfree RAM=0KB`) -> when VRAM (down to ~18MB free in heavy scenes)
     * exhausts, textures have NO fallback -> black. Lowering the threshold
     * gives vitaGL a RAM pool but risks the engine OOMing (threshold=2MB
     * previously crashed boot). The safe balance is UNKNOWN without the real
     * numbers, so: (1) make it a DEVICE-FILE tunable (ux0:data/pvz2/
     * vram_reserve.txt = MB, default 180) so it can be dialed in WITHOUT a
     * rebuild, and (2) LOG the free memory + resulting pool sizes so we can
     * tune precisely. Clamp to a sane 32..208MB.
     *
     * NOTE 2026-07-03: default LOWERED 180->64. The RAM pool = free_user(~96MB)
     * - ram_reserve, so 180 meant a ZERO texture-RAM pool (no fallback) — which
     * forced very aggressive texture downsampling (blurry 3D). With reserve=64
     * we hand vitaGL a ~32MB RAM texture pool: when VRAM (CDRAM) fills, textures
     * fall back to RAM instead of corrupting CDRAM / GPUCRASH. That safety net is
     * what lets us relax the downsampler (see dsamp_min_dim).
     *
     * NOTE 2026-07-06 (PvZ2, vitaGL): LOWERED 64->32. With PVR gone (freed ~68MB
     * of main RAM the old budget reserved for the PVR driver), free_user is now
     * ~74MB here but the engine no longer competes for a PVR pool. At reserve=64
     * the RAM pool was only ~10MB and 92% used by frame 5, so the FIRST real
     * asset-load burst filled VRAM with no RAM fallback -> GXM GPUCRASH (confirmed:
     * hard GPU crash right as glCompressed/TexImage2D started streaming real OBB
     * textures). reserve=32 gives a ~42MB RAM fallback pool (4x). Tunable without
     * a rebuild via ux0:data/pvz2/vram_reserve.txt; lower further if it still
     * GPUCRASHes, raise if the engine OOMs at boot. */
    int ram_reserve_mb = 32;
    {
        FILE *rf = fopen(DATA_PATH "vram_reserve.txt", "r");
        if (rf) {
            int v = 0;
            if (fscanf(rf, "%d", &v) == 1 && v >= 32 && v <= 208) {
                ram_reserve_mb = v;
            }
            fclose(rf);
        }
    }
    {
        SceKernelFreeMemorySizeInfo info;
        info.size = sizeof(info);
        if (sceKernelGetFreeMemorySize(&info) == 0) {
            l_info("gl_init MEM (pre-vglInit): free_user=%uKB free_cdram=%uKB free_phycont=%uKB ram_reserve=%dMB",
                   (unsigned)(info.size_user / 1024), (unsigned)(info.size_cdram / 1024),
                   (unsigned)(info.size_phycont / 1024), ram_reserve_mb);
        }
    }
    /* Enlarge the GXM ring buffers beyond their tiny defaults (VDM 128KB, vertex
     * 2MB, fragment 512KB). A heavy 3D scene submits enough draws/geometry to
     * stall waiting on the default rings; enlarging is cheap (~+2.4MB) and removes
     * those CPU<->GPU ring waits = steadier fps in busy scenes. Must precede
     * vglInit. Default ON (very low risk — just larger buffers); opt-out via
     * no_gxm_tune.txt. */
    { FILE *nt = fopen(DATA_PATH "no_gxm_tune.txt", "r");
      if (nt) { fclose(nt); l_info("gl_init: GXM ring-buffer tuning DISABLED (no_gxm_tune.txt)"); }
      else {
          vglSetVDMBufferSize(512 * 1024);          /* 128KB -> 512KB */
          vglSetVertexBufferSize(4 * 1024 * 1024);  /* 2MB   -> 4MB   */
          vglSetFragmentBufferSize(1024 * 1024);    /* 512KB -> 1MB   */
          vglSetCircularPoolSize(PVZ2_VERTEX_POOL_BYTES);
          l_info("gl_init: GXM rings enlarged (VDM=512K vtx=4M frag=1M), vertex pool %uKB",
                 PVZ2_VERTEX_POOL_BYTES / 1024u);
      } }
    /* Fragment programs stay cached across blend changes (gxm_fragment_cache.c);
     * no_frag_cache.txt sends every change back through the shader patcher. */
    { FILE *nf = fopen(DATA_PATH "no_frag_cache.txt", "r");
      if (nf) { fclose(nf); pvz2_fragment_cache_set_enabled(0);
                l_info("gl_init: fragment program cache DISABLED (no_frag_cache.txt)"); } }
    /* Game glFinish/glFlush calls are skipped (see glFinish_soloader);
     * gl_sync.txt passes them to vitaGL again. */
    { FILE *gs = fopen(DATA_PATH "gl_sync.txt", "r");
      if (gs) { fclose(gs); pvz2_gl_sync_honored = 1; }
      telemetry_log("GPU", "game glFinish/glFlush %s", pvz2_gl_sync_honored ? "honored (gl_sync.txt)" : "skipped"); }
    /* Keep cached GPU pools opt-in: cache coherence needs device validation
     * against the linked vitaGL build. Triple buffering and VRAM-first allocation
     * are already vitaGL defaults. */
    { FILE *cm = fopen(DATA_PATH "cached_mem.txt", "r");
      if (cm) { fclose(cm); vglUseCachedMem(GL_TRUE);
                l_info("gl_init: vglUseCachedMem(TRUE) — cached internal pools (faster CPU uploads) [EXPERIMENTAL]"); } }
    vglSetupGarbageCollector(160, 0x00070000);
    telemetry_log("CPU", "vitaGL garbage collector shares cores0-2 priority160");
    pvz2_initialize_vitagl(ram_reserve_mb);
    /* Hold every presented frame for two vblanks (vitaGL's EGL swap interval;
     * the game's own eglSwapInterval calls are ignored). */
    extern uint32_t vsync_interval;            /* vitaGL global (vgl.c) */
    vsync_interval = PVZ2_VBLANKS_PER_FRAME;

    /* Initialize the compiler with the system allocator, then expose the
     * successful initialization to vitaGL so it does not initialize twice. */
    extern GLboolean is_shark_online;          /* vitaGL global (gxm.c) */
    shark_set_allocators(malloc, free);
    const char *compiler_path = "ur0:data/external/libshacccg.suprx";
    int sk = shark_init(compiler_path);
    if (sk < 0) sk = shark_init(compiler_path = "ur0:data/libshacccg.suprx");
    l_info("gl_init: shark_init = 0x%08X (%d)", (unsigned)sk, sk);
    if (sk >= 0) {
        is_shark_online = GL_TRUE;
        /* This port inherited O0 shaders from a different game's loader. Use
         * O2 for sustained rendering; link timing separates initial compilation
         * stalls from steady menu/animation cost in device logs. */
        vglSetupRuntimeShaderCompiler(SHARK_OPT_DEFAULT, GL_TRUE, GL_TRUE, GL_TRUE);
        telemetry_log("GPU", "shader optimization O2; native resolution, no MSAA");
        pvz2_configure_shader_cache(compiler_path);
        l_info("gl_init: forced is_shark_online=1 (runtime shader compiler up via malloc)");
    } else {
        fatal_error("The shader compiler could not load (0x%08x).\nReinstall libshacccg.suprx with ShaRKBR33D,\nthen reboot your Vita.\n\nExpected: ur0:data/libshacccg.suprx\nor ur0:data/external/libshacccg.suprx", (unsigned)sk);
    }

    /* Native resolution is the supported default. The engine uses surface
     * dimensions for its viewport; the experimental rs.txt override requires
     * a smaller render target before enabling the offscreen path. */
    {
        FILE *force_rs = fopen(DATA_PATH "rs.txt", "r");
        if (force_rs) { fclose(force_rs);
            if (render_w < RS_NATIVE_W || render_h < RS_NATIVE_H) rs_init(render_w, render_h);
        } else {
            l_info("render-scale DISABLED for PvZ2 (game renders native 960x544 straight to display)");
        }
    }

    /* Loading-screen overlay: OFF BY DEFAULT (2026-07-03, user request — the
     * game's own transitions look cleaner without our extra overlay after the
     * Android logo). Opt IN by creating ux0:data/pvz2/loadscreen.txt. The old
     * noloadscreen.txt still force-disables (harmless now that off is default). */
    {
        FILE *on = fopen(DATA_PATH "loadscreen.txt", "r");
        FILE *off = fopen(DATA_PATH "noloadscreen.txt", "r");
        if (on && !off) {
            fclose(on);
            loading_screen_init(RS_NATIVE_W, RS_NATIVE_H);
            g_loadscreen_ready = loading_screen_is_ready();
            l_info("LS: loading-screen overlay ENABLED by loadscreen.txt ready=%d", g_loadscreen_ready);
        } else {
            if (on) fclose(on);
            if (off) fclose(off);
            l_info("LS: loading-screen overlay off by default");
        }
    }

    telemetry_log("PACING", "fixed 30 FPS; vblank-locked, swap interval %u", PVZ2_VBLANKS_PER_FRAME);

}

void gl_swap() {
    static unsigned int s_swap_counter = 0;
    if (g_rs_active) {
        /* Bilinear-upscale the low-res render into the native display, THEN present.
         * draw FB is left at 0 so vglSwapBuffers presents the upscaled image.
         * Y is FLIPPED (dstY0/dstY1 swapped): vitaGL flips for the display when
         * presenting FB 0 directly, but an FBO->FB0 blit does not, so without this
         * the upscaled image comes out upside-down.
         * DYNAMIC-RES: read back only the sub-rect the frame rendered into
         * (g_dynres_scale of the FBO) and stretch it to native. */
        /* Present reads the sub-rect the frame rendered into = FBO scaled by the
         * committed frame scale (every main viewport was scaled by the same value,
         * so render extent and blit source always agree — no zoom). */
        int blit_w = g_rs_w, blit_h = g_rs_h;
        if (g_dynres_applied < 0.999f) {
            blit_w = (int)(g_rs_w * g_dynres_applied); if (blit_w < 32) blit_w = 32;
            blit_h = (int)(g_rs_h * g_dynres_applied); if (blit_h < 32) blit_h = 32;
        }
        g_blit_w = blit_w; g_blit_h = blit_h;   /* for the diag log */
        glBindFramebuffer(GL_READ_FRAMEBUFFER, g_rs_fbo);
        glBindFramebuffer(GL_DRAW_FRAMEBUFFER, 0);
        glBlitFramebuffer(0, 0, blit_w, blit_h, 0, RS_NATIVE_H, RS_NATIVE_W, 0,
                          GL_COLOR_BUFFER_BIT, GL_LINEAR);
    }
    controller_draw_cursor();
    /* Release the frame on its vblank (see vblank_pacer.h). */
    {
        static Pvz2VblankPacer pacer;
        unsigned wait = pvz2_vblank_wait(&pacer, (uint32_t)sceDisplayGetVcount());
        if (wait) sceDisplayWaitVblankStartMulti(wait);
    }
    /* Present without synchronous framebuffer readback diagnostics. */
    pvz2_vertex_pool_sample();
    launch_state_mark_gl_phase(1);   /* in vglSwapBuffers (present) */
    vglSwapBuffers((pvz2_numeric_active() || pvz2_visual_active()) ? GL_TRUE : GL_FALSE);
    launch_state_mark_gl_phase(0);   /* present returned */
    if (g_rs_active) {
        glBindFramebuffer(GL_FRAMEBUFFER, g_rs_fbo); /* next frame renders into the FBO again */
        g_rendering_to_main = 1;
    }
    /* DYNAMIC-RES adjust: work = time from last present to this frame's gl_swap
     * ENTRY (t_entry) = the frame's real sim+render cost, EXCLUDING the present-lock
     * delay. Over the ~30fps budget => drop resolution fast; comfortable headroom =>
     * raise slowly. Asymmetric step = snappy on load spikes, no oscillation. If even
     * at the floor the frame is >budget it's CPU/decode-bound (loads) and res can't
     * help — those still dip, which is expected. */
    if (g_rs_active && dynres_enabled()) {
        uint64_t now_p = sceKernelGetSystemTimeWide();
        if (g_dynres_last_present_us) {
            /* TRUE frame time = present-to-present (includes the GPU wait inside
             * vglSwapBuffers, which the old CPU-side measure missed). The present-
             * lock pads fast frames up to the 30fps period (~33.3ms), so a HELD
             * frame reads ~33.3ms and a DROPPED one reads ~50ms (missed a vblank).
             * EMA-smooth it, ignore multi-second load stalls, and steer on it. */
            uint64_t period = now_p - g_dynres_last_present_us;
            if (period < 100000ULL) {  /* skip load/decode stalls — dynres tracks framerate, not loads */
                if (g_dynres_ema_us == 0) g_dynres_ema_us = period;
                else g_dynres_ema_us = (g_dynres_ema_us * 92ULL + period * 8ULL) / 100ULL;
                if (g_dynres_ema_us > 37000ULL) {          /* averaging worse than ~27fps -> shed pixels fast */
                    if (g_dynres_scale > g_dynres_floor) {
                        g_dynres_scale -= 0.05f;
                        if (g_dynres_scale < g_dynres_floor) g_dynres_scale = g_dynres_floor;
                    }
                } else if (g_dynres_ema_us < 34500ULL) {   /* holding ~30fps -> probe resolution back up slowly */
                    if (g_dynres_scale < 1.0f) {
                        g_dynres_scale += 0.02f;
                        if (g_dynres_scale > 1.0f) g_dynres_scale = 1.0f;
                    }
                }
            }
            static unsigned s_dl = 0;   /* DIAG: dynres state every 64 frames */
            if ((s_dl++ & 0x3fU) == 0)
                l_info("DYNRES: period=%lluus ema=%lluus fps~%u scale=%.2f applied=%.2f blit=%dx%d rs=%dx%d",
                       (unsigned long long)period, (unsigned long long)g_dynres_ema_us,
                       (unsigned)(period ? 1000000ULL / period : 0),
                       g_dynres_scale, g_dynres_applied, g_blit_w, g_blit_h, g_rs_w, g_rs_h);
        }
        g_dynres_last_present_us = now_p;
        /* COMMIT the target scale for the NEXT frame (once, here — not tied to any
         * specific viewport call, which was the bug: applied stayed 1.0). */
        g_dynres_applied = g_dynres_scale;
    }
    s_swap_counter++;

    /* DIP PROFILER: log only severe render stalls with the draw-call /
     * vertex load that frame, so a sustained stutter shows whether it's
     * draw/GPU-bound (high draws) or stalling elsewhere (low draws). Cheap:
     * fires only on dips, and the logger is buffered. */
    {
        static uint64_t s_last_us = 0;
        uint64_t now_us = sceKernelGetSystemTimeWide();
        if (s_last_us) {
            uint32_t dt_ms = (uint32_t)((now_us - s_last_us) / 1000ULL);
            if (dt_ms > 350U) {
                l_info("DIP-RENDER frame=%u dt=%ums draws=%u verts=%lu",
                       s_swap_counter, dt_ms, g_frame_draw_calls, g_frame_draw_verts);
            }
        }
        s_last_us = now_us;
        pvz2_draws_window += g_frame_draw_calls;
        pvz2_verts_window += g_frame_draw_verts;
        if (g_frame_draw_calls > pvz2_draws_max) pvz2_draws_max = g_frame_draw_calls;
        ++pvz2_draw_frames;
        g_frame_draw_calls = 0;
        g_frame_draw_verts = 0;
    }
    // Record a real frame-present heartbeat so telemetry/watchdog can tell
    // "actually rendering" apart from "input loop ticking over a black screen".
    launch_state_mark_present();
    if (s_swap_counter <= 8 || (s_swap_counter & 0x3ffU) == 0U) {
        /* Log vitaGL's per-pool FREE memory so we can see EXACTLY which GPU pool
         * exhausts when the 3D diorama loads (textures are tiny ~20MB, so the
         * CDRAM/phycont stall is from vitaGL's vertex/uniform/param pools or
         * geometry). VRAM=CDRAM, RAM=USER_RW, SLOW=PHYCONT. */
        l_info("gl_swap count=%u VGLfree: VRAM=%uKB RAM=%uKB PHYCONT=%uKB",
               s_swap_counter,
               (unsigned)(vglMemFree(VGL_MEM_VRAM) / 1024u),
               (unsigned)(vglMemFree(VGL_MEM_RAM) / 1024u),
               (unsigned)(vglMemFree(VGL_MEM_PHYCONT) / 1024u));
    }
}
#endif /* !USE_PVR_PSP2 */

void glBindVertexArrayOES_soloader(GLuint array) {
#ifdef USE_PVR_PSP2
    glBindVertexArrayOES(array);
#else
    glBindVertexArray(array);
#endif
}

void glDeleteVertexArraysOES_soloader(GLsizei n, const GLuint *arrays) {
#ifdef USE_PVR_PSP2
    glDeleteVertexArraysOES(n, arrays);
#else
    glDeleteVertexArrays(n, arrays);
#endif
}

void glGenVertexArraysOES_soloader(GLsizei n, GLuint *arrays) {
#ifdef USE_PVR_PSP2
    glGenVertexArraysOES(n, arrays);
#else
    glGenVertexArrays(n, arrays);
#endif
}

void glDrawElementsInstancedEXT_soloader(GLenum mode, GLsizei count, GLenum type,
                                         const void *indices, GLsizei instancecount) {
#ifdef USE_PVR_PSP2
    glDrawElementsInstancedEXT(mode, count, type, indices, instancecount);
#else
    glDrawElementsInstanced(mode, count, type, indices, instancecount);
#endif
}

void glVertexAttribDivisorEXT_soloader(GLuint index, GLuint divisor) {
#ifdef USE_PVR_PSP2
    glVertexAttribDivisorEXT(index, divisor);
#else
    glVertexAttribDivisor(index, divisor);
#endif
}

static GLenum normalize_texture_internalformat(GLenum internalformat) {
    switch (internalformat) {
        case GL_RGBA8:
        case GL_SRGB8_ALPHA8:
        case GL_BGRA_EXT:
            return GL_RGBA;
        case GL_RGB8:
            return GL_RGB;
        default:
            return internalformat;
    }
}

static int texture_upload_should_log(unsigned int count, GLenum err) {
#if MCSM_FAST_FINAL_RUNTIME
    (void)count;
    return err != GL_NO_ERROR;
#else
    return count <= 64U || err != GL_NO_ERROR || (count & 0x3ffU) == 0U;
#endif
}

static GLenum drain_gl_errors_limited(void) {
    GLenum first = GL_NO_ERROR;
    for (unsigned int i = 0; i < 8U; ++i) {
        GLenum err = glGetError();
        if (err == GL_NO_ERROR) {
            break;
        }
        if (first == GL_NO_ERROR) {
            first = err;
        }
    }
    return first;
}

static int gl_draw_diag_should_log(unsigned int count, GLenum pre_err, GLenum query_err, GLenum err) {
#if MCSM_FAST_FINAL_RUNTIME
    (void)count;
    return pre_err != GL_NO_ERROR ||
           query_err != GL_NO_ERROR ||
           err != GL_NO_ERROR;
#else
    return count <= 96U ||
           pre_err != GL_NO_ERROR ||
           query_err != GL_NO_ERROR ||
           err != GL_NO_ERROR ||
           (count & 0x3ffU) == 0U;
#endif
}

static GLint gl_get_int_for_diag(GLenum pname, GLenum *query_err) {
    GLint value = 0;
    glGetIntegerv(pname, &value);
    GLenum err = drain_gl_errors_limited();
    if (query_err && *query_err == GL_NO_ERROR) {
        *query_err = err;
    }
    return value;
}

#define GL_DIAG_TEX_UNIT_CAP 16

static GLenum g_diag_active_texture = GL_TEXTURE0;
static GLuint g_diag_bound_texture_2d[GL_DIAG_TEX_UNIT_CAP];
/* Current active unit's texture, not the last texture bound on any unit. */
static GLuint s_texlru_bound = 0;

/* POT-awareness for the wrap fix. The blanket REPEAT->CLAMP clamp (see
 * clamp_repeat_wrap) keeps NPOT textures complete on GXM, but it also kills
 * legitimate TILING on power-of-two world textures -> stretched/garbage gameplay
 * surfaces. Record each texture's POT status at upload time so we can let POT
 * textures keep GL_REPEAT while still clamping NPOT (and unknown, to be safe).
 * 0 = unknown, 1 = POT, 2 = NPOT. Indexed by GL texture id. */
#define GL_TEX_POT_CAP 16384
static uint8_t g_tex_pot[GL_TEX_POT_CAP];

static int gl_is_pow2(GLsizei v) {
    return v > 0 && (v & (v - 1)) == 0;
}

static void gl_tex_mark_pot(GLuint id, GLsizei w, GLsizei h) {
    if (id == 0 || id >= GL_TEX_POT_CAP) {
        return;
    }
    g_tex_pot[id] = (gl_is_pow2(w) && gl_is_pow2(h)) ? 1u : 2u;
}

static int gl_tex_is_known_pot(GLuint id) {
    return id != 0 && id < GL_TEX_POT_CAP && g_tex_pot[id] == 1u;
}

static int gl_texture_unit_index(GLenum texture) {
    if (texture < GL_TEXTURE0) {
        return -1;
    }
    unsigned int idx = (unsigned int)(texture - GL_TEXTURE0);
    if (idx >= GL_DIAG_TEX_UNIT_CAP) {
        return -1;
    }
    return (int)idx;
}

static int gl_sampler_diag_should_log(unsigned int count, GLenum pre_err, GLenum err) {
#if MCSM_FAST_FINAL_RUNTIME
    (void)count;
    return pre_err != GL_NO_ERROR ||
           err != GL_NO_ERROR;
#else
    return count <= 64U ||
           pre_err != GL_NO_ERROR ||
           err != GL_NO_ERROR ||
           (count & 0x1fffU) == 0U;
#endif
}

void glActiveTexture_soloader(GLenum texture) {
    static unsigned int s_count = 0;
    s_count++;

#if MCSM_FAST_FINAL_RUNTIME
    glActiveTexture(texture);
    if (gl_texture_unit_index(texture) >= 0) {
        g_diag_active_texture = texture;
        s_texlru_bound = g_diag_bound_texture_2d[gl_texture_unit_index(texture)];
    }
    (void)s_count;
#else
    GLenum pre_err = drain_gl_errors_limited();
    glActiveTexture(texture);
    GLenum err = glGetError();

    if (err == GL_NO_ERROR && gl_texture_unit_index(texture) >= 0) {
        g_diag_active_texture = texture;
        s_texlru_bound = g_diag_bound_texture_2d[gl_texture_unit_index(texture)];
    }

    if (gl_sampler_diag_should_log(s_count, pre_err, err)) {
        l_info("glActiveTexture #%u unit=0x%X idx=%d pre=0x%X err=0x%X",
               s_count,
               (unsigned)texture,
               gl_texture_unit_index(texture),
               (unsigned)pre_err,
               (unsigned)err);
    }
#endif
}

/* ---------------------------------------------------------------------------
 * Texture LRU eviction cap (2026-06-21).
 * The Telltale engine re-uploads textures repeatedly with fresh GL names and
 * NEVER calls glDeleteTextures, so GPU texture memory grows without bound ->
 * CDRAM exhausts -> glCompressedTexImage2D OOMs (err=0x505) -> the render
 * thread can't finish the frame -> RenderThread::FinishFrame (called from
 * ScenePreload) waits forever -> the game thread deadlocks -> black screen.
 * No streaming/caching path on Vita avoids this (proven across many builds:
 * OOM count only grows). So we bound it: track every texture's GPU bytes and,
 * before an upload that would exceed a budget, glDeleteTextures the least-
 * recently-BOUND textures (the abandoned duplicate/orphan copies the engine
 * never reuses). Textures currently bound to any unit are never evicted, so
 * the live working set is preserved. All map mutation is confined to the one
 * GL thread (the upload thread) to stay lock-free and safe.
 * ------------------------------------------------------------------------- */
#define TEXLRU_SLOTS  8192u
#ifdef USE_PVR_PSP2
#define TEXLRU_BUDGET (40u * 1024u * 1024u)  /* byte backstop */
#else
/* vitaGL 2026-06-29: the 40MB byte budget was STILL evicting on vitaGL even though
 * the texture-OBJECT cap (TEXLRU_MAXTEX) was disabled — gameplay needs >40MB of
 * textures, so the LRU glDeleteTextures'd in-use ones every few draws. Observed:
 * 2901 compressed uploads for ~362 distinct textures (~8x re-upload thrash) ->
 * (a) deleted-but-still-used textures sampled as GARBAGE ("colorful blocks in
 * random places") and (b) constant PVRTC re-decode/re-upload throttled the 3D
 * scene to ~10fps while small resident UI textures stayed smooth. vitaGL has no
 * texture-object limit and VRAM has headroom (85MB free), so disable the budget
 * (huge value -> never evicts). OOM is still handled by the 1x1 placeholder. */
#define TEXLRU_BUDGET (1024u * 1024u * 1024u)
#endif
/* The PVR driver dies DETERMINISTICALLY at ~the 242nd live texture object
 * (err=0x505 regardless of free memory — 52MB CDRAM free; raising ULT 256->2048
 * didn't move it). It's a hard texture-OBJECT count limit. So cap the number of
 * live texture objects well under it by glDeleteTextures-ing the least-recently-
 * bound ones (freeing driver slots). 160 leaves wide margin and is far above the
 * per-frame working set. */
#ifdef USE_PVR_PSP2
#define TEXLRU_MAXTEX 180u  /* PVR_PSP2 has a ~220-260 texture-OBJECT ceiling; cap live objects under it. */
#else
#define TEXLRU_MAXTEX 1000000u  /* vitaGL has NO texture-object limit — eviction is unnecessary AND harmful (glDeleteTextures-ing textures the engine still uses crashes during scene loads). Effectively disabled. */
#endif
#ifdef USE_PVR_PSP2
typedef struct { GLuint id; GLuint bytes; uint32_t use; } texlru_ent;
static texlru_ent s_texlru[TEXLRU_SLOTS];
static uint32_t   s_texlru_total = 0;
static uint32_t   s_texlru_count = 0;
static uint32_t   s_texlru_clock = 0;
static uint32_t   s_texlru_evicted = 0;
/* The engine's intended upload target, captured from the glBindTexture ARGUMENT.
 * We cannot trust GL_TEXTURE_BINDING_2D: under pressure PVR's bind fails and the
 * query returns 0. The bind argument is the real id about to be uploaded to.
 * NOTE: no thread guard — GL is single-context (serialized across threads via
 * eglMakeCurrent), so map access never truly overlaps. The old on_gl_thread
 * guard rejected the upload thread and made the whole cap a silent no-op. */

static texlru_ent *texlru_lookup(GLuint id, int insert) {
    uint32_t h = (id * 2654435761u) & (TEXLRU_SLOTS - 1u);
    for (uint32_t i = 0; i < TEXLRU_SLOTS; i++) {
        uint32_t s = (h + i) & (TEXLRU_SLOTS - 1u);
        if (s_texlru[s].bytes && s_texlru[s].id == id) return &s_texlru[s];
        if (s_texlru[s].bytes == 0) {
            if (!insert) return NULL;
            s_texlru[s].id = id; s_texlru[s].use = 0; return &s_texlru[s];
        }
    }
    return NULL;
}
static int texlru_is_live(GLuint id) {
    if (!id) return 1;
    for (int u = 0; u < GL_DIAG_TEX_UNIT_CAP; u++)
        if (g_diag_bound_texture_2d[u] == id) return 1;
    return 0;
}
static void texlru_touch(GLuint id) {
    if (!id) return;
    texlru_ent *e = texlru_lookup(id, 0);
    if (e) e->use = ++s_texlru_clock;
}
static void texlru_make_room(GLuint need, GLuint keep_id) {
    int did_evict = 0;
    while (s_texlru_count >= TEXLRU_MAXTEX || s_texlru_total + need > TEXLRU_BUDGET) {
        texlru_ent *victim = NULL;
        for (uint32_t i = 0; i < TEXLRU_SLOTS; i++) {
            texlru_ent *e = &s_texlru[i];
            if (!e->bytes || e->id == keep_id || texlru_is_live(e->id)) continue;
            if (!victim || e->use < victim->use) victim = e;
        }
        if (!victim) break;                 /* only live textures remain */
        GLuint vid = victim->id;
        glDeleteTextures(1, &vid);
        (void)glGetError();
        s_texlru_total -= victim->bytes;
        s_texlru_count--;
        did_evict = 1;
        if (++s_texlru_evicted <= 12u || (s_texlru_evicted & 0xFFu) == 0u)
            l_info("TEXLRU: evicted #%u tex=%u (live count=%u total=%uKB)",
                   s_texlru_evicted, vid, s_texlru_count, s_texlru_total / 1024u);
        victim->id = 0; victim->bytes = 0; victim->use = 0;
    }
    /* PVR DEFERS the texture-object free until the GPU drains — glFlush wasn't
     * enough (residual err=0x505 unchanged). glFinish blocks until the GPU is
     * idle, which actually reclaims the deleted object slots before the next
     * uploads. Slow, but only fires while we're over the cap during a load burst
     * (a one-time cost), and correctness beats speed here. */
    if (did_evict) glFinish();
}
static void texlru_record(GLuint id, GLuint bytes) {
    if (!id) return;
    if (bytes == 0) bytes = 1;               /* keep slot nonzero = live */
    texlru_ent *e = texlru_lookup(id, 1);
    if (!e) return;                          /* table full: skip (rare) */
    if (e->bytes) s_texlru_total -= e->bytes; /* replacing a prior upload */
    else          s_texlru_count++;          /* brand-new texture object */
    e->bytes = bytes; e->use = ++s_texlru_clock;
    s_texlru_total += bytes;
}
/* Before an upload: free LRU non-live texture objects so we stay under the
 * driver's object-count limit (and byte backstop). */
static void texlru_before_upload(GLint bound_tex, GLsizei bytes) {
    texlru_make_room((GLuint)(bytes > 0 ? bytes : 1), (GLuint)(bound_tex > 0 ? bound_tex : 0));
}
static void texlru_after_upload(GLint bound_tex, GLsizei bytes, GLenum err) {
    if (bound_tex <= 0 || err != GL_NO_ERROR) return;
    texlru_record((GLuint)bound_tex, (GLuint)(bytes > 0 ? bytes : 1));
}
#else
/* VitaGL owns texture lifetime. The old PVR table was never cleared on
 * deletion; once full, every bind could scan all 8192 slots, even with
 * eviction supposedly disabled. Eliminate that per-sprite work entirely. */
static inline void texlru_touch(GLuint id) { (void)id; }
static inline void texlru_before_upload(GLint id, GLsizei bytes) { (void)id; (void)bytes; }
static inline void texlru_after_upload(GLint id, GLsizei bytes, GLenum err) {
    (void)id; (void)bytes; (void)err;
}
#endif

void glBindTexture_soloader(GLenum target, GLuint texture) {
    static unsigned int s_count = 0;
    s_count++;

    const int active_idx = gl_texture_unit_index(g_diag_active_texture);
#if MCSM_FAST_FINAL_RUNTIME
    glBindTexture(target, texture);
    if (target == GL_TEXTURE_2D) {
        s_texlru_bound = texture;
        texlru_touch(texture);
        if (active_idx >= 0) {
            g_diag_bound_texture_2d[active_idx] = texture;
        }
    }
    (void)s_count;
#else
    GLenum pre_err = drain_gl_errors_limited();
    glBindTexture(target, texture);
    GLenum err = glGetError();

    if (target == GL_TEXTURE_2D) {
        /* Capture the intended target unconditionally (the GL bind may report a
         * stale OOM error but the engine still means to upload to `texture`). */
        s_texlru_bound = texture;
        texlru_touch(texture);
        if (err == GL_NO_ERROR && active_idx >= 0)
            g_diag_bound_texture_2d[active_idx] = texture;
    }

    if (gl_sampler_diag_should_log(s_count, pre_err, err)) {
        l_info("glBindTexture #%u target=0x%X texture=%u active=0x%X idx=%d pre=0x%X err=0x%X",
               s_count,
               (unsigned)target,
               texture,
               (unsigned)g_diag_active_texture,
               active_idx,
               (unsigned)pre_err,
               (unsigned)err);
    }
#endif
}

GLboolean glIsProgram_soloader(GLuint program) {
    if (!program) return GL_FALSE;
#ifndef USE_PVR_PSP2
    /* This vitaGL version indexes its fixed table without checking the handle.
     * Zero underflows it, and out-of-range IDs read unrelated driver memory. */
    if (program > PVZ2_VGL_PROGRAM_LIMIT) return GL_FALSE;
#endif
    return glIsProgram(program);
}

void glDeleteProgram_soloader(GLuint program) {
    /* The game's cleanup can pass zero directly as well as query validity.
     * Never let those calls reach the driver's unchecked program table. */
    if (!program) return;
    program_caches_invalidate(program);
    if (g_uniform_current_program == program) {
        g_uniform_current_program = 0;
        g_last_mat4_have = 0;
    }
    /* Clear our caches even if a loader-owned driver call already deleted the
     * native object. The same numeric name may be allocated again later. */
    if (glIsProgram_soloader(program)) glDeleteProgram(program);
}

void glUseProgram_soloader(GLuint program) {
    static unsigned int s_count = 0;
    s_count++;

#if MCSM_FAST_FINAL_RUNTIME
    /* render-7 hardware reports zero redundant binds. Avoid its extra query
     * on every program switch; keep real binding semantics and count switches. */
    ++pvz2_program_binds;
    glUseProgram(program);
    g_uniform_current_program = program;
    (void)s_count;
#else
    GLenum pre_err = drain_gl_errors_limited();
    glUseProgram(program);
    GLenum err = glGetError();
    if (err == GL_NO_ERROR) {
        g_uniform_current_program = program;
    }

    /* Don't log on pre_err: a benign persistent GL_INVALID_ENUM lingers every
     * frame (an unsupported cap somewhere), which made this fire ~4777x/run. The
     * first 64 + any error THIS call produces is plenty. */
    if (s_count <= 64U || err != GL_NO_ERROR) {
        l_info("glUseProgram #%u program=%u pre=0x%X err=0x%X",
               s_count,
               program,
               (unsigned)pre_err,
               (unsigned)err);
    }
#endif
}

void glVertexAttribPointer_soloader(GLuint index, GLint size, GLenum type,
                                    GLboolean normalized, GLsizei stride,
                                    const void *pointer) {
    static unsigned int s_count = 0;
    s_count++;

    /* Capture attribute 0 (vertex position) so the composite-to-screen fix can
     * measure the quad's real pixel extent. Only when it's a client-side array
     * (no VBO bound); a VBO-backed attr can't be read from the CPU pointer. */
    if (index == 0 && comp_fix_enabled()) {
        GLint ab = 0; glGetIntegerv(GL_ARRAY_BUFFER_BINDING, &ab);
        g_attr0_arraybuf = ab;
        g_attr0_ptr    = pointer;
        g_attr0_stride = stride;
        g_attr0_type   = type;
        g_attr0_size   = size;
    }

#if MCSM_FAST_FINAL_RUNTIME
    glVertexAttribPointer(index, size, type, normalized, stride, pointer);
    (void)s_count;
#else
    GLenum pre_err = drain_gl_errors_limited();
    GLenum query_err = GL_NO_ERROR;
    GLint program = gl_get_int_for_diag(GL_CURRENT_PROGRAM, &query_err);
    GLint array_buffer = gl_get_int_for_diag(GL_ARRAY_BUFFER_BINDING, &query_err);

    glVertexAttribPointer(index, size, type, normalized, stride, pointer);
    GLenum err = glGetError();

    if (gl_draw_diag_should_log(s_count, pre_err, query_err, err)) {
        l_info("glVertexAttribPointer #%u idx=%u size=%d type=0x%X norm=%u stride=%d ptr=%p program=%d array_buf=%d pre=0x%X qerr=0x%X err=0x%X",
               s_count,
               index,
               size,
               (unsigned)type,
               (unsigned)normalized,
               stride,
               pointer,
               program,
               array_buffer,
               (unsigned)pre_err,
               (unsigned)query_err,
               (unsigned)err);
    }
#endif
}

static void glDrawArrays_soloader_impl(GLenum mode, GLint first, GLsizei count) {
    static unsigned int s_count = 0;
    s_count++;
    g_frame_draw_calls++; g_frame_draw_verts += (unsigned long)count;
    if (s_count <= 250) l_info("DRAW glDrawArrays #%u mode=0x%X first=%d count=%d prog=%d",
                               s_count, mode, first, count, (int)g_uniform_current_program);
    /* DIAG: what FBO + TEXTURE do the draws use? If a draw samples a 1x1 black
     * placeholder (from the OOM fallback), that quad is black -> black screen. */
    { static int n = 0; if (n++ < 30) {
        GLint fb = -1, tex = -1;
        glGetIntegerv(0x8CA6 /*GL_FRAMEBUFFER_BINDING*/, &fb);
        glGetIntegerv(0x8069 /*GL_TEXTURE_BINDING_2D*/, &tex);
        l_warn("[DRAW] #%d fbo=%d tex=%d prog=%d", n, (int)fb, (int)tex, (int)g_uniform_current_program); } }

    /* COMPOSITE-TO-SCREEN FIX + DIAG: a draw with FB0 (framebuffer 0) bound is the
     * game compositing its rendered scene to the display. If its projection matrix
     * is degenerate (the black-screen bug), repair it to a correct screen ortho. */
    if (comp_fix_enabled()) {
        GLint fb = -2;
        glGetIntegerv(0x8CA6 /*GL_FRAMEBUFFER_BINDING*/, &fb);
        if (fb == 0 && g_last_mat4_have) {
            /* snapshot for the gl_swap diagnostic (throttled there) */
            for (int i = 0; i < 16; i++) g_comp_mat4[i] = g_last_mat4[i];
            { GLint t = -1; glGetIntegerv(0x8069, &t); g_comp_src_tex = t; }
            g_comp_prog = (int)g_uniform_current_program;
            if (comp_fix_enabled() && g_last_mat4_loc >= 0 && mat4_is_degenerate(g_last_mat4)) {
                float m[16];
                float minx, maxx, miny, maxy;
                int measured = composite_measure_extent(first, count, &minx, &maxx, &miny, &maxy);
                if (!measured) { minx = 0; maxx = (float)RS_NATIVE_W; miny = 0; maxy = (float)RS_NATIVE_H; }
                ortho_flip(m, minx, maxx, miny, maxy);
                glUniformMatrix4fv(g_last_mat4_loc, 1, GL_FALSE, m);
                g_comp_extent_x = maxx; g_comp_extent_y = maxy;
                static unsigned s_fix = 0;
                if (s_fix++ < 8 || (s_fix % 600u) == 0u)
                    l_warn("[COMPFIX] repaired composite matrix loc=%d prog=%d measured=%d extent x[%.1f..%.1f] y[%.1f..%.1f]",
                           (int)g_last_mat4_loc, g_comp_prog, measured, minx, maxx, miny, maxy);
            }
        }
    }

#if MCSM_FAST_FINAL_RUNTIME
    GLenum pre_err = GL_NO_ERROR;
    GLenum fb_status = GL_FRAMEBUFFER_COMPLETE;
    GLint framebuffer = 0;
    #ifdef PVZ2_DRAW_DIAGNOSTICS
    {
        pre_err = drain_gl_errors_limited();
        glGetIntegerv(GL_FRAMEBUFFER_BINDING, &framebuffer);
        fb_status = glCheckFramebufferStatus(GL_FRAMEBUFFER);
    }
    #endif
    launch_state_mark_draw((unsigned)mode, (int)count, 0u, (int)g_uniform_current_program);
    glDrawArrays(mode, first, count);
    launch_state_mark_gl_phase(0);
    #ifdef PVZ2_DRAW_DIAGNOSTICS
    {
        GLenum err = glGetError();
        l_info("[PvZ2 DRAWSTATE] #%u fbo=%d status=0x%X program=%u pre=0x%X err=0x%X",
               s_count, framebuffer, (unsigned)fb_status,
               (unsigned)g_uniform_current_program, (unsigned)pre_err, (unsigned)err);
    }
    #endif
#else
    GLenum pre_err = drain_gl_errors_limited();
    GLenum query_err = GL_NO_ERROR;
    GLint program = gl_get_int_for_diag(GL_CURRENT_PROGRAM, &query_err);
    GLint array_buffer = gl_get_int_for_diag(GL_ARRAY_BUFFER_BINDING, &query_err);
    GLint framebuffer = gl_get_int_for_diag(GL_FRAMEBUFFER_BINDING, &query_err);

    launch_state_mark_draw((unsigned)mode, (int)count, 0u, program);
    glDrawArrays(mode, first, count);
    launch_state_mark_gl_phase(0);
    GLenum err = glGetError();

    if (gl_draw_diag_should_log(s_count, pre_err, query_err, err)) {
        l_info("glDrawArrays #%u mode=0x%X first=%d count=%d program=%d array_buf=%d fb=%d pre=0x%X qerr=0x%X err=0x%X",
               s_count,
               (unsigned)mode,
               first,
               count,
               program,
               array_buffer,
               framebuffer,
               (unsigned)pre_err,
               (unsigned)query_err,
               (unsigned)err);
    }
#endif
}

/* Vertex upload logging (texture uploads are logged in the existing
 * glTexImage2D_soloader / glCompressedTexImage2D_soloader below). */
void glBufferData_soloader(GLenum target, GLsizeiptr size, const void *data, GLenum usage) {
    static unsigned int s = 0;
    if (++s <= 300) l_info("UPLOAD glBufferData #%u target=0x%X size=%d data=%p usage=0x%X",
                           s, (unsigned)target, (int)size, data, (unsigned)usage);
    glBufferData(target, size, data, usage);
}

static void glDrawElements_soloader_impl(GLenum mode, GLsizei count, GLenum type, const void *indices) {
    static unsigned int s_count = 0;
    s_count++;
    g_frame_draw_calls++; g_frame_draw_verts += (unsigned long)count;
    if (s_count <= 120) l_info("DRAW glDrawElements #%u mode=0x%X count=%d type=0x%X idx=%p prog=%d",
                               s_count, mode, count, type, indices, (int)g_uniform_current_program);

#if MCSM_FAST_FINAL_RUNTIME
    launch_state_mark_draw((unsigned)mode, (int)count, (unsigned)type, (int)g_uniform_current_program);
    glDrawElements(mode, count, type, indices);
    launch_state_mark_gl_phase(0);
    (void)s_count;
#else
    GLenum pre_err = drain_gl_errors_limited();
    GLenum query_err = GL_NO_ERROR;
    GLint program = gl_get_int_for_diag(GL_CURRENT_PROGRAM, &query_err);
    GLint array_buffer = gl_get_int_for_diag(GL_ARRAY_BUFFER_BINDING, &query_err);
    GLint element_buffer = gl_get_int_for_diag(GL_ELEMENT_ARRAY_BUFFER_BINDING, &query_err);
    GLint framebuffer = gl_get_int_for_diag(GL_FRAMEBUFFER_BINDING, &query_err);

    launch_state_mark_draw((unsigned)mode, (int)count, (unsigned)type, program);
    glDrawElements(mode, count, type, indices);
    launch_state_mark_gl_phase(0);
    GLenum err = glGetError();

    if (gl_draw_diag_should_log(s_count, pre_err, query_err, err)) {
        l_info("glDrawElements #%u mode=0x%X count=%d type=0x%X indices=%p program=%d array_buf=%d elem_buf=%d fb=%d pre=0x%X qerr=0x%X err=0x%X",
               s_count,
               (unsigned)mode,
               count,
               (unsigned)type,
               indices,
               program,
               array_buffer,
               element_buffer,
               framebuffer,
               (unsigned)pre_err,
               (unsigned)query_err,
               (unsigned)err);
    }
#endif
}

/* Wrap the GPU-sync GL calls with phase markers (4=clear 5=finish 6=flush) so a
 * render-thread wedge in one of them shows up in the watchdog snapshot (glphase).
 * These were mapped direct to vitaGL; the freeze sits in an uninstrumented call
 * between draws and these are the only blocking candidates left. */
void glClear_soloader(GLbitfield mask) {
    launch_state_mark_gl_phase(4);
    glClear(mask);
    launch_state_mark_gl_phase(0);
}

/* Game-issued GPU syncs are skipped in the vitaGL build. vitaGL's glFinish ends
 * the current scene and blocks until the GPU is idle; its glFlush also ends the
 * scene, so the next draw pays for starting another scene on the same target.
 * vitaGL keeps scenes in submission order, copies client arrays and texture
 * data when they are passed in, defers frees to its collector, and its own
 * readback paths (glReadPixels, queries) wait for the GPU themselves. The one
 * visible difference: a texture rewritten in place with glTexSubImage2D after
 * a finish now also shows its new contents in draws issued before the finish
 * in the same frame. A per-frame glFinish would make each frame cost game time
 * PLUS GPU time instead of the larger of the two, which busy waves and effects
 * cannot afford. gl_sync.txt (read in gl_init) restores both calls. The PVR
 * build keeps them: that driver needs a finish to resolve tiles before an FBO
 * is sampled. */
void glFinish_soloader(void) {
#ifndef USE_PVR_PSP2
    if (!pvz2_gl_sync_honored) { ++pvz2_gl_finish_skipped; return; }
#endif
    launch_state_mark_gl_phase(5);
    glFinish();
    launch_state_mark_gl_phase(0);
}

void glFlush_soloader(void) {
#ifndef USE_PVR_PSP2
    if (!pvz2_gl_sync_honored) { ++pvz2_gl_flush_skipped; return; }
#endif
    launch_state_mark_gl_phase(6);
    glFlush();
    launch_state_mark_gl_phase(0);
}

static GLint push_unpack_alignment_one(void) {
    GLint old_align = 4;
    glGetIntegerv(GL_UNPACK_ALIGNMENT, &old_align);
    if (glGetError() != GL_NO_ERROR) {
        old_align = 4;
    }

    if (old_align != 1) {
        glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
        (void)drain_gl_errors_limited();
    }
    return old_align;
}

static void pop_unpack_alignment(GLint old_align) {
    if (old_align > 0 && old_align != 1) {
        glPixelStorei(GL_UNPACK_ALIGNMENT, old_align);
        (void)drain_gl_errors_limited();
    }
}

static uint8_t *convert_bgra_to_rgba(const uint8_t *src, GLsizei width, GLsizei height) {
    if (!src || width <= 0 || height <= 0) {
        return NULL;
    }

    const size_t pixel_count = (size_t)width * (size_t)height;
    if (pixel_count > (SIZE_MAX / 4U)) {
        return NULL;
    }

    uint8_t *dst = malloc(pixel_count * 4U);
    if (!dst) {
        return NULL;
    }

    for (size_t i = 0; i < pixel_count; ++i) {
        const size_t o = i * 4U;
        dst[o + 0] = src[o + 2];
        dst[o + 1] = src[o + 1];
        dst[o + 2] = src[o + 0];
        dst[o + 3] = src[o + 3];
    }

    return dst;
}

static uint8_t *convert_rgba4444_to_rgba8888(const uint16_t *src, GLsizei width, GLsizei height) {
    if (!src || width <= 0 || height <= 0) {
        return NULL;
    }

    const size_t w = (size_t)width;
    const size_t h = (size_t)height;
    if (w > (SIZE_MAX / h)) {
        return NULL;
    }

    const size_t pixel_count = w * h;
    if (pixel_count > (SIZE_MAX / 4U)) {
        return NULL;
    }

    uint8_t *dst = malloc(pixel_count * 4U);
    if (!dst) {
        return NULL;
    }

    for (size_t i = 0; i < pixel_count; ++i) {
        const uint16_t v = src[i];
        const uint8_t r = (uint8_t)((v >> 12) & 0x0FU);
        const uint8_t g = (uint8_t)((v >> 8) & 0x0FU);
        const uint8_t b = (uint8_t)((v >> 4) & 0x0FU);
        const uint8_t a = (uint8_t)(v & 0x0FU);
        const size_t o = i * 4U;
        dst[o + 0] = (uint8_t)((r << 4) | r);
        dst[o + 1] = (uint8_t)((g << 4) | g);
        dst[o + 2] = (uint8_t)((b << 4) | b);
        dst[o + 3] = (uint8_t)((a << 4) | a);
    }

    return dst;
}

static int rgba8888_byte_count(GLsizei width, GLsizei height, size_t *out_bytes) {
    if (!out_bytes || width <= 0 || height <= 0) {
        return 0;
    }

    const size_t w = (size_t)width;
    const size_t h = (size_t)height;
    if (w > (SIZE_MAX / h)) {
        return 0;
    }

    const size_t pixel_count = w * h;
    if (pixel_count > (SIZE_MAX / 4U)) {
        return 0;
    }

    *out_bytes = pixel_count * 4U;
    return 1;
}

static uint8_t *alloc_zero_rgba8888(GLsizei width, GLsizei height) {
    size_t byte_count = 0;
    if (!rgba8888_byte_count(width, height, &byte_count)) {
        return NULL;
    }

    uint8_t *dst = malloc(byte_count);
    if (!dst) {
        return NULL;
    }

    memset(dst, 0, byte_count);
    return dst;
}

static uint8_t *convert_rgb565_to_rgba8888(const uint16_t *src, GLsizei width, GLsizei height) {
    if (!src || width <= 0 || height <= 0) {
        return NULL;
    }

    size_t byte_count = 0;
    if (!rgba8888_byte_count(width, height, &byte_count)) {
        return NULL;
    }

    const size_t pixel_count = byte_count / 4U;
    uint8_t *dst = malloc(byte_count);
    if (!dst) {
        return NULL;
    }

    for (size_t i = 0; i < pixel_count; ++i) {
        const uint16_t v = src[i];
        const uint8_t r = (uint8_t)((v >> 11) & 0x1FU);
        const uint8_t g = (uint8_t)((v >> 5) & 0x3FU);
        const uint8_t b = (uint8_t)(v & 0x1FU);
        const size_t o = i * 4U;
        dst[o + 0] = (uint8_t)((r << 3) | (r >> 2));
        dst[o + 1] = (uint8_t)((g << 2) | (g >> 4));
        dst[o + 2] = (uint8_t)((b << 3) | (b >> 2));
        dst[o + 3] = 0xFFU;
    }

    return dst;
}

/* The game uploads only level 0 and never calls glGenerateMipmap, yet it sets
 * mipmapping min-filters on textures. A texture with a mipmap min-filter but no
 * mip levels is INCOMPLETE and samples as solid black/flat colour — exactly the
 * "backgrounds are just colours" symptom. Downgrade mipmap min-filters to their
 * non-mipmap base so single-level textures stay complete and sample correctly. */
static GLint demipmap_min_filter(GLenum pname, GLint param) {
    if (pname != 0x2801 /*GL_TEXTURE_MIN_FILTER*/) return param;
    switch (param) {
        case 0x2700: /*NEAREST_MIPMAP_NEAREST*/
        case 0x2702: /*NEAREST_MIPMAP_LINEAR */ return 0x2600; /*GL_NEAREST*/
        case 0x2701: /*LINEAR_MIPMAP_NEAREST */
        case 0x2703: /*LINEAR_MIPMAP_LINEAR  */ return 0x2601; /*GL_LINEAR*/
        default: return param;
    }
}

/* DIAGNOSTIC (2026-06-21): log the texture filter/wrap the game sets so we can
 * see why uploaded textures still render flat/wrong — e.g. a mipmap min-filter
 * on a now-mip-less texture (incomplete -> flat), or GL_REPEAT wrap on an NPOT
 * texture (incomplete on SGX). pname 0x2800=MAG 0x2801=MIN 0x2802=WRAP_S
 * 0x2803=WRAP_T; param 0x2600=NEAREST 0x2601=LINEAR 0x2700-0x2703=mip modes
 * 0x2901=REPEAT 0x812F=CLAMP_TO_EDGE. */
static void log_tex_param(GLenum target, GLenum pname, GLint param, GLint applied) {
    static unsigned int s_tp = 0;
    if (gl_verbose_diag_enabled() && (s_tp++ < 96U || (s_tp & 0x3FFU) == 0U)) {
        l_info("glTexParameter target=0x%X pname=0x%X param=0x%X->0x%X",
               (unsigned)target, (unsigned)pname, (unsigned)param, (unsigned)applied);
    }
}

/* GAME-WIDE FIX (2026-06-21): PowerVR SGX makes a NON-power-of-two texture with
 * GL_REPEAT wrap INCOMPLETE -> it samples as solid black. The game sets WRAP_S/T
 * = GL_REPEAT on many textures (UI atlases, character maps) which are NPOT, so
 * they render flat/untextured everywhere. We can't cheaply know POT/NPOT here,
 * so clamp EVERY GL_REPEAT to GL_CLAMP_TO_EDGE — that keeps all textures
 * complete (menu/UI/character art don't tile; at worst an edge texel repeats
 * instead of black, which is the right trade to actually SHOW textures). */
static GLuint gl_currently_bound_texture_2d(void) {
    int unit = gl_texture_unit_index(g_diag_active_texture);
    if (unit < 0) {
        return 0;
    }
    return g_diag_bound_texture_2d[unit];
}

/* POT-AWARE 2026-06-29: clamp REPEAT->CLAMP only for NPOT (and unknown)
 * textures, which GXM needs. Power-of-two textures tile fine on GXM, so let
 * them keep GL_REPEAT — otherwise every tiling world surface in gameplay gets
 * stretched/garbled. */
static GLint clamp_repeat_wrap(GLenum pname, GLint param) {
    if ((pname == 0x2802 /*WRAP_S*/ || pname == 0x2803 /*WRAP_T*/) &&
        param == 0x2901 /*GL_REPEAT*/) {
        if (gl_tex_is_known_pot(gl_currently_bound_texture_2d())) {
            return param; /* POT: tiling is safe, keep REPEAT */
        }
        return 0x812F; /*GL_CLAMP_TO_EDGE*/
    }
    return param;
}

void glTexParameteri_soloader(GLenum target, GLenum pname, GLint param) {
    GLint applied = clamp_repeat_wrap(pname, demipmap_min_filter(pname, param));
    log_tex_param(target, pname, param, applied);
    glTexParameteri(target, pname, applied);
}

void glTexParameterf_soloader(GLenum target, GLenum pname, GLfloat param) {
    GLint applied = clamp_repeat_wrap(pname, demipmap_min_filter(pname, (GLint)param));
    log_tex_param(target, pname, (GLint)param, applied);
    glTexParameterf(target, pname, (GLfloat)applied);
}

void glTexParameteriv_soloader(GLenum target, GLenum pname, const GLint *params) {
    if (pname == 0x2801 /*GL_TEXTURE_MIN_FILTER*/ && params) {
        const GLint param = demipmap_min_filter(pname, params[0]);
        glTexParameteri(target, pname, param);
        return;
    }
    /* This vitaGL declaration predates the standard const-qualified input. */
    glTexParameteriv(target, pname, (GLint *)params);
}

void glTexParameterfv_soloader(GLenum target, GLenum pname, const GLfloat *params) {
    if (pname == 0x2801 /*GL_TEXTURE_MIN_FILTER*/ && params) {
        const GLfloat param = (GLfloat)demipmap_min_filter(pname, (GLint)params[0]);
        glTexParameterf(target, pname, param);
        return;
    }
    /* vitaGL has no glTexParameterfv; forward the scalar form (all texture
     * params PvZ2 sets are single-valued). */
    if (params) glTexParameterf(target, pname, params[0]);
}

void glTexParameterx_soloader(GLenum target, GLenum pname, GLfixed param) {
    /* glTexParameterx is a no-op stub in pvr_gles_stubs.c. Route through
     * glTexParameteri (a real PVR GLES2 function) with the demipmapped
     * value so texture parameters are actually applied to the driver. */
    glTexParameteri(target, pname, demipmap_min_filter(pname, (GLint)param));
}

void glTexParameterxv_soloader(GLenum target, GLenum pname, const GLfixed *params) {
    if (pname == 0x2801 /*GL_TEXTURE_MIN_FILTER*/ && params) {
        const GLint param = demipmap_min_filter(pname, (GLint)params[0]);
        glTexParameteri(target, pname, param);
        return;
    }
    /* For non-min-filter params, convert fixed-point to int and use glTexParameteri */
    if (params) {
        glTexParameteri(target, pname, (GLint)params[0]);
    }
}

/* Telltale uploads single-level textures and never sets a min filter, so they
 * keep the GL default (NEAREST_MIPMAP_LINEAR) which makes a mipmap-less texture
 * INCOMPLETE -> GLES2 samples it as a flat color. Force a non-mipmap filter
 * right after upload so every texture is complete. Only touch GL_TEXTURE_2D and
 * swallow our own error so the engine's glGetError() sees a clean state. */
/* Telltale uploads only level 0 textures and the GL default min filter is
 * GL_NEAREST_MIPMAP_LINEAR, which makes single-level textures INCOMPLETE on
 * PowerVR — they sample as flat colors instead of the actual image. Fix only
 * the min filter after upload. On PVR we glFlush first so queued draw commands
 * with the old texture state finish before we change the filter. */
static inline void force_complete_filter(GLenum target) {
    if (target != 0x0DE1 /*GL_TEXTURE_2D*/) return;
    glTexParameteri(target, 0x2801 /*GL_TEXTURE_MIN_FILTER*/, 0x2601 /*GL_LINEAR*/);
    (void)drain_gl_errors_limited();
}

/* ETC1 (GL_ETC1_RGB8_OES) is sampled natively by the GPU: the linked vitaGL
 * uploads it as SCE_GXM_TEXTURE_FORMAT_ETC1_1BGR at 4 bits per texel and full
 * resolution, and etc1_sub_image_native() covers the sub-image updates vitaGL
 * lacks. Emulators without GXM ETC1 (vitaGL's own Vita3K build disables it)
 * can opt into this RGBA8 software decoder with userdata/etc1_decode.txt; it
 * costs 8x the memory and halves atlases of 1024 texels and more. */
/* Reused output storage: fused ETC1 reduction never materializes a full atlas. */
static uint8_t *g_etc1_scratch = NULL;
static size_t   g_etc1_scratch_sz = 0;
static uint8_t *etc1_scratch(size_t need) {
    if (need > g_etc1_scratch_sz) {
        uint8_t *nb = (uint8_t *)malloc(need);
        if (!nb) return NULL;                       /* keep the old buffer if a grow fails */
        if (g_etc1_scratch) free(g_etc1_scratch);
        g_etc1_scratch = nb; g_etc1_scratch_sz = need;
    }
    return g_etc1_scratch;
}
static uint8_t *etc1_decode_rgba8_scaled(const uint8_t *src, int w, int h, int half) {
    if (w < 1 || h < 1 || w > 4096 || h > 4096) return NULL;
    size_t bytes = (size_t)(half ? w / 2 : w) * (half ? h / 2 : h) * 4u;
    if (!bytes) return NULL;
    uint8_t *out = etc1_scratch(bytes);
    if (!out || !pvz2_pixels_convert_into(src, w, h,
        half ? PVZ2_ETC1_HALF : PVZ2_ETC1_RGBA, out, bytes)) return NULL;
    return out;
}
static uint8_t *etc1_decode_rgba8(const uint8_t *src, int w, int h) {
    return etc1_decode_rgba8_scaled(src, w, h, 0);
}
static int etc1_decode_enabled(void) {
    static int e = -1;
    if (e < 0) { e = 0; FILE *f = fopen(DATA_PATH "etc1_decode.txt", "r"); if (f) { fclose(f); e = 1; } }
    return e;
}

/* Large data-bearing art (1024+ in both dimensions) keeps full resolution
 * while it fits in VRAM with PVZ2_TEXTURE_HEADROOM to spare. Otherwise it is
 * halved as RGBA8, as RC29 always did. Only VRAM counts: a full-size RGBA8
 * atlas is 16MB, and one placed in main RAM is sampled over the bus the CPU
 * also needs, the slowest place for the GPU's busiest textures. The headroom
 * keeps VRAM for the many smaller native ETC1/A8 textures loaded later and for
 * render targets. tex_full.txt never halves; tex_dsamp_min.txt always halves
 * from the size it names, as older builds did.
 * Returns -1 for an image below that size, else 1 to halve, 0 to keep. */
#define PVZ2_TEXTURE_HEADROOM (32u * 1024u * 1024u)
static int texture_large_decision(int width, int height, unsigned bytes_per_pixel) {
    static int g_tex_dsamp_min = -1, g_tex_dsamp_forced = 0;
    if (g_tex_dsamp_min < 0) {
        g_tex_dsamp_min = 1024;
        FILE *tf = fopen(DATA_PATH "tex_full.txt", "r");
        if (tf) { fclose(tf); g_tex_dsamp_min = 1 << 30; }  /* disabled */
        FILE *mf = fopen(DATA_PATH "tex_dsamp_min.txt", "r");
        if (mf) {
            int v = 0;
            if (fscanf(mf, "%d", &v) == 1 && v >= 64 && v <= 4096) { g_tex_dsamp_min = v; g_tex_dsamp_forced = 1; }
            fclose(mf);
        }
    }
    if (width < g_tex_dsamp_min || height < g_tex_dsamp_min) return -1;
    if (g_tex_dsamp_forced) return 1;
    const size_t need = (((size_t)width + 7u) & ~(size_t)7u) * (size_t)height * bytes_per_pixel;
    return vglMemFree(VGL_MEM_VRAM) < need + PVZ2_TEXTURE_HEADROOM;
}
static int texture_reduce_dimensions(int width, int height) {
    const int halve = texture_large_decision(width, height, 4u);
    if (halve < 0) return 0;
    if (halve) ++pvz2_large_halved; else ++pvz2_large_full;
    return halve;
}

static void dsamp_mark(GLuint id);
static int dsamp_is(GLuint id);
static int texfail_is(GLuint id);
static void texture_marks_reset(GLuint id);
static void texture_error(GLenum err, GLsizei width, GLsizei height);
static void texture_placeholder(GLenum target, int width, int height);
static void glTexImage2D_pvz2_impl(GLenum target, GLint level, GLint internalformat,
                       GLsizei width, GLsizei height, GLint border,
                       GLenum format, GLenum type, const void *pixels);

/* ETC1 stores complete 4x4 blocks, including at partial image edges. Check
 * the payload before the decoder reads it, and bound scratch allocation. */
static int etc1_payload_valid(int width, int height, int bytes) {
    if (width <= 0 || height <= 0 || width > 4096 || height > 4096 || bytes <= 0) return 0;
    return (uint64_t)((width + 3) / 4) * ((height + 3) / 4) * 8 == (uint64_t)bytes;
}

/* vitaGL has no glCompressedTexSubImage2D. Write the blocks straight into
 * the bound native ETC1 texture, in the layout vitaGL's upload uses. */
static GLenum etc1_sub_image_native(GLenum target, GLint xoffset, GLint yoffset,
                                    GLsizei width, GLsizei height, GLsizei bytes, const void *data) {
    if (target != GL_TEXTURE_2D) return GL_INVALID_ENUM;
    if (!data || !etc1_payload_valid(width, height, bytes) ||
        xoffset < 0 || yoffset < 0 || (xoffset & 3) || (yoffset & 3)) return GL_INVALID_VALUE;
    SceGxmTexture *gxm = vglGetGxmTexture(target);
    if (!gxm || sceGxmTextureGetType(gxm) != SCE_GXM_TEXTURE_SWIZZLED ||
        ((uint32_t)sceGxmTextureGetFormat(gxm) & 0xFF000000u) != (uint32_t)SCE_GXM_TEXTURE_BASE_FORMAT_ETC1)
        return GL_INVALID_OPERATION;
    const uint32_t tex_w = sceGxmTextureGetWidth(gxm), tex_h = sceGxmTextureGetHeight(gxm);
    const uint32_t right = (uint32_t)xoffset + (uint32_t)width, bottom = (uint32_t)yoffset + (uint32_t)height;
    /* Partial blocks only at the texture's own right/bottom edge. */
    if (right > tex_w || bottom > tex_h ||
        ((width & 3) && right != tex_w) || ((height & 3) && bottom != tex_h)) return GL_INVALID_VALUE;
    uint8_t *storage = (uint8_t *)sceGxmTextureGetData(gxm);
    if (!storage) return GL_INVALID_OPERATION;
    pvz2_etc1_write_blocks(storage, tex_w, tex_h, (uint32_t)xoffset / 4u, (uint32_t)yoffset / 4u,
                           ((uint32_t)width + 3u) / 4u, ((uint32_t)height + 3u) / 4u, (const uint8_t *)data);
    return GL_NO_ERROR;
}

/* Uploads are cold paths. Loader-owned drawing can bypass our wrappers. */
static void texture_sync_upload_binding(GLenum target) {
    if (target != GL_TEXTURE_2D) return;
    GLint active = GL_TEXTURE0, bound = 0;
    glGetIntegerv(GL_ACTIVE_TEXTURE, &active);
    glGetIntegerv(GL_TEXTURE_BINDING_2D, &bound);
    int unit = gl_texture_unit_index((GLenum)active);
    if (unit >= 0) {
        g_diag_active_texture = (GLenum)active;
        g_diag_bound_texture_2d[unit] = (GLuint)bound;
    }
    s_texlru_bound = (GLuint)bound;
}

void glCompressedTexImage2D_soloader(GLenum target, GLint level, GLenum internalformat,
                                     GLsizei width, GLsizei height, GLint border,
                                     GLsizei imageSize, const void *data) {
    texture_sync_upload_binding(target);
    static unsigned int s_count = 0;
    s_count++;
    if (s_count <= 300) l_info("UPLOAD glCompressedTexImage2D #%u %dx%d ifmt=0x%X size=%d data=%p",
                               s_count, (int)width, (int)height, (unsigned)internalformat, (int)imageSize, data);

    /* (Reverted the 512 cap 2026-06-21: its single-texture tracking broke on
     * interleaved uploads -> dropped a background texture's promoted base level
     * -> that layer went black. And texture data is tiny anyway (~10MB total:
     * mostly 256x256). The real OOM is render-target/CPU-heap memory, not
     * texture size.) Keep the harmless mip-level>0 drop only — MIN_FILTER is
     * pinned LINEAR so level 0 alone stays complete. */
    if (level > 0) {
        return;
    }

    GLenum pre_err = drain_gl_errors_limited();
    GLenum query_err = GL_NO_ERROR;
    GLint bound_texture = gl_get_int_for_diag(GL_TEXTURE_BINDING_2D, &query_err);
    gl_tex_mark_pot((GLuint)bound_texture, width, height);
    mcsm_scene_load_tick(); /* keep the loading screen alive during scene loads */

    /* Decode ETC1 -> RGBA8 and upload as a normal texture (removes base format 0x84000000
     * from the pipeline -> samplable on Vita3K, correct on real Vita). */
    if (internalformat == GL_ETC1_RGB8_OES && etc1_decode_enabled()) {
        if (!etc1_payload_valid(width, height, imageSize)) {
            texture_error(GL_INVALID_VALUE, width, height);
            return;
        }
        int half = texture_reduce_dimensions(width, height);
        uint8_t *rgba = data ? etc1_decode_rgba8_scaled(data, width, height, half) : NULL;
        if (data && !rgba) {
            texture_error(GL_OUT_OF_MEMORY, width, height);
            texture_placeholder(target, width, height);
            return;
        }
        /* Both native upload branches check failure before filter setup can
         * consume its error. The reduced branch already owns final-size pixels. */
        if (half) {
            /* Compressed storage is sampled art, including a NULL definition.
             * Decode/box-filter directly into the final-size CPU buffer. */
            texture_marks_reset(s_texlru_bound);
            (void)drain_gl_errors_limited();
            glTexImage2D(target, 0, GL_RGBA, width / 2, height / 2, border,
                         GL_RGBA, GL_UNSIGNED_BYTE, rgba);
            GLenum error = glGetError();
            texture_error(error, width, height);
            if (error) texture_placeholder(target, width, height);
            else dsamp_mark(s_texlru_bound);
        } else glTexImage2D_pvz2_impl(target, 0, GL_RGBA, width, height, border,
                                    GL_RGBA, GL_UNSIGNED_BYTE, rgba);
        force_complete_filter(target);
        return; /* rgba belongs to the reusable decoder scratch block. */
    }

    /* vitaGL swizzles the full block grid from the payload: never let a
     * short one be read past its end. */
    if (internalformat == GL_ETC1_RGB8_OES && data && !etc1_payload_valid(width, height, imageSize)) {
        texture_error(GL_INVALID_VALUE, width, height);
        return;
    }
    if (level == 0 && target == GL_TEXTURE_2D) texture_marks_reset(s_texlru_bound);
    uint8_t *zero_compressed = NULL;
    const void *upload_data = data;
    int zero_upload = 0;

    if (!data && imageSize > 0) {
        zero_compressed = malloc((size_t)imageSize);
        if (zero_compressed) {
            memset(zero_compressed, 0, (size_t)imageSize);
            upload_data = zero_compressed;
            zero_upload = 1;
        } else {
            l_warn("glCompressedTexImage2D: failed to allocate %d zero bytes for fmt=0x%X size=%dx%d.",
                   imageSize,
                   (unsigned)internalformat,
                   width,
                   height);
        }
    }

    texlru_before_upload((GLint)s_texlru_bound, imageSize);
    glCompressedTexImage2D(target, level, internalformat, width, height, border, imageSize, upload_data);
    GLenum err = glGetError();
    texture_error(err, width, height);
    static unsigned compressed_errors;
    if (err && compressed_errors++ < 16)
        telemetry_log("TEXTURE_COMPRESSED", "id=%u level=%d size=%dx%d format=0x%x bytes=%d error=0x%x",
            s_texlru_bound, level, width, height, internalformat, imageSize, err);
    texlru_after_upload((GLint)s_texlru_bound, imageSize, err);
    /* OOM FALLBACK (2026-06-22): when the compressed upload won't fit (PVR_PSP2
     * texture-object/pool ceiling — eviction gets close but a burst residual
     * remains), the texture is left empty/failed, and the engine's load-complete
     * wait (ScenePreload/FinishFrame) hangs forever on it. Instead define a 1x1
     * RGBA placeholder so the texture is VALID: it samples as a flat colour, but
     * the loader STOPS WAITING and the menu renders instead of stalling. */
    if (err == 0x0505 /* GL_OUT_OF_MEMORY */ && level == 0 && target == 0x0DE1) {
        texture_placeholder(target, width, height);
        err = GL_NO_ERROR;
    }
    force_complete_filter(target);

    if (texture_upload_should_log(s_count, err) ||
        pre_err != GL_NO_ERROR ||
        query_err != GL_NO_ERROR ||
        (zero_upload && gl_verbose_diag_enabled())) {
        l_info("glCompressedTexImage2D #%u target=0x%X tex=%d level=%d fmt=0x%X size=%dx%d border=%d bytes=%d data=%p upload=%p zero=%d pre=0x%X qerr=0x%X err=0x%X",
               s_count,
               (unsigned)target,
               bound_texture,
               level,
               (unsigned)internalformat,
               width,
               height,
               border,
               imageSize,
               data,
               upload_data,
               zero_upload,
               (unsigned)pre_err,
               (unsigned)query_err,
               (unsigned)err);
    }

    free(zero_compressed);
}

void glCompressedTexSubImage2D_soloader(GLenum target, GLint level, GLint xoffset,
                                        GLint yoffset, GLsizei width, GLsizei height,
                                        GLenum format, GLsizei imageSize,
                                        const void *data) {
    /* Mip levels >0 are dropped (see glCompressedTexImage2D_soloader); their
     * sub-image fills target a non-existent level, so skip them. */
    if (level > 0) {
        return;
    }
    if (format == GL_ETC1_RGB8_OES && etc1_decode_enabled()) {
        texture_sync_upload_binding(target);
        if (texfail_is(s_texlru_bound)) return;
        if (!data || !etc1_payload_valid(width, height, imageSize)) {
            texture_error(GL_INVALID_VALUE, width, height);
            return;
        }
        int half = dsamp_is(s_texlru_bound);
        if (xoffset < 0 || yoffset < 0 ||
            (half && ((xoffset & 1) || (yoffset & 1) || width < 2 || height < 2))) {
            texture_error(GL_INVALID_VALUE, width, height);
            return;
        }
        uint8_t *rgba = etc1_decode_rgba8_scaled(data, width, height, half);
        if (!rgba) { texture_error(GL_OUT_OF_MEMORY, width, height); return; }
        /* Update the existing atlas, including nonzero offsets. Defining a
         * new image here discarded the rest of the atlas at offset 0, while
         * all nonzero-offset updates were silently ignored. */
        if (half) {
            (void)drain_gl_errors_limited();
            GLint old_align = push_unpack_alignment_one();
            glTexSubImage2D(target, level, xoffset / 2, yoffset / 2, width / 2, height / 2,
                           GL_RGBA, GL_UNSIGNED_BYTE, rgba);
            GLenum error = glGetError();
            pop_unpack_alignment(old_align);
            texture_error(error, width, height);
            force_complete_filter(target);
        } else glTexSubImage2D_soloader(target, level, xoffset, yoffset, width, height,
                                      GL_RGBA, GL_UNSIGNED_BYTE, rgba);
        return;
    }
    if (format == GL_ETC1_RGB8_OES) {
        texture_sync_upload_binding(target);
        if (texfail_is(s_texlru_bound)) return;
        GLenum error = etc1_sub_image_native(target, xoffset, yoffset, width, height, imageSize, data);
        texture_error(error, width, height);
        return;
    }
    if (xoffset == 0 && yoffset == 0) {
        glCompressedTexImage2D_soloader(target, level, format, width, height, 0, imageSize, data);
    }
}

/* Box-downsample an RGBA8888 image by 2x. Returns a malloc'd buffer (caller
 * frees) or NULL on failure. Used to shrink the menu's large 1024² RGBA art:
 * those are the dominant GPU consumer (~32MB of the ~47MB texture load) and the
 * engine samples with normalized UVs, so a half-res copy renders identically. */
static uint8_t *downsample_rgba8888_2x(const uint8_t *src, int w, int h) {
    return pvz2_pixels_convert(src, w, h, PVZ2_RGBA_HALF);
}

/* Set of texture IDs whose storage we allocated at half-res, so glTexSubImage2D
 * knows to downsample its data and halve its region to match. Keyed by the
 * active unit's binding. Single GL context -> no lock needed. */
#define DSAMP_SLOTS 2048u
static GLuint s_dsamp[DSAMP_SLOTS];
static void dsamp_mark(GLuint id) {
    if (!id) return;
    uint32_t h = (id * 2654435761u) & (DSAMP_SLOTS - 1u);
    for (uint32_t i = 0; i < DSAMP_SLOTS; i++) {
        uint32_t s = (h + i) & (DSAMP_SLOTS - 1u);
        if (s_dsamp[s] == id) return;
        if (s_dsamp[s] == 0) { s_dsamp[s] = id; return; }
    }
}
static int dsamp_is(GLuint id) {
    if (!id) return 0;
    uint32_t h = (id * 2654435761u) & (DSAMP_SLOTS - 1u);
    for (uint32_t i = 0; i < DSAMP_SLOTS; i++) {
        uint32_t s = (h + i) & (DSAMP_SLOTS - 1u);
        if (s_dsamp[s] == id) return 1;
        if (s_dsamp[s] == 0) return 0;
    }
    return 0;
}

/* ---- Depth-stencil render-target shim (2026-06-23) ------------------------
 * In-game the engine creates GL_DEPTH_STENCIL (0x84F9) *textures* for its 3D
 * scene FBO depth attachment. vitaGL only supports depth as RENDERBUFFERS, so
 * those texture allocations fail (GL_INVALID_VALUE 0x501) and the scene FBO ends
 * up with NO depth buffer -> depth testing is off -> the ground/dirt mesh
 * overdraws the whole scene (looks like "dirt everywhere", no real 3D). Shim:
 * when a depth-stencil texture is allocated, create a matching GL_DEPTH24_STENCIL8
 * renderbuffer and remember texid->rbo; when that texture is later attached to an
 * FBO depth/stencil slot, attach the renderbuffer instead. Depth can no longer be
 * *sampled* (soft particles / DOF lose their depth source) but the depth TEST
 * works, which is what makes the 3D actually render. */
#ifndef GL_DEPTH_STENCIL
#define GL_DEPTH_STENCIL 0x84F9
#endif
#ifndef GL_DEPTH_STENCIL_ATTACHMENT
#define GL_DEPTH_STENCIL_ATTACHMENT 0x821A
#endif
#ifndef GL_DEPTH_ATTACHMENT
#define GL_DEPTH_ATTACHMENT 0x8D00
#endif
#ifndef GL_STENCIL_ATTACHMENT
#define GL_STENCIL_ATTACHMENT 0x8D20
#endif
#ifndef GL_RENDERBUFFER_BINDING
#define GL_RENDERBUFFER_BINDING 0x8CA7
#endif

#define MCSM_DEPTHTEX_MAX 32
static struct { GLuint tex; GLuint rbo; } g_depthtex_map[MCSM_DEPTHTEX_MAX];

static GLuint depthtex_lookup(GLuint tex) {
    if (!tex) return 0;
    for (int i = 0; i < MCSM_DEPTHTEX_MAX; ++i) {
        if (g_depthtex_map[i].tex == tex) return g_depthtex_map[i].rbo;
    }
    return 0;
}

static GLuint depthtex_make(GLuint tex, GLsizei w, GLsizei h) {
    int slot = -1;
    for (int i = 0; i < MCSM_DEPTHTEX_MAX; ++i) {
        if (g_depthtex_map[i].tex == tex) { slot = i; break; }          /* reuse */
        if (slot < 0 && g_depthtex_map[i].tex == 0) slot = i;           /* first free */
    }
    if (slot < 0) return 0;
    GLuint rbo = g_depthtex_map[slot].rbo;
    GLint prev_rb = 0;
    glGetIntegerv(GL_RENDERBUFFER_BINDING, &prev_rb);
    if (!rbo) glGenRenderbuffers(1, &rbo);
    glBindRenderbuffer(GL_RENDERBUFFER, rbo);
    glRenderbufferStorage(GL_RENDERBUFFER, GL_DEPTH24_STENCIL8, w, h);
    glBindRenderbuffer(GL_RENDERBUFFER, (GLuint)prev_rb);
    g_depthtex_map[slot].tex = tex;
    g_depthtex_map[slot].rbo = rbo;
    return rbo;
}

/* Redirect depth/stencil-texture FBO attachments to the shadow renderbuffer. */
void glFramebufferTexture2D_soloader(GLenum target, GLenum attachment,
                                     GLenum textarget, GLuint texture, GLint level) {
    GLuint rbo = depthtex_lookup(texture);
    if (rbo && (attachment == GL_DEPTH_STENCIL_ATTACHMENT ||
                attachment == GL_DEPTH_ATTACHMENT ||
                attachment == GL_STENCIL_ATTACHMENT)) {
        glFramebufferRenderbuffer(target, GL_DEPTH_STENCIL_ATTACHMENT, GL_RENDERBUFFER, rbo);
        static unsigned int s = 0;
        if (s++ < 16U) {
            l_info("glFramebufferTexture2D: depth tex=%u att=0x%X -> renderbuffer %u",
                   (unsigned)texture, (unsigned)attachment, (unsigned)rbo);
        }
        return;
    }
    glFramebufferTexture2D(target, attachment, textarget, texture, level);
    { static unsigned int s_fb = 0; if (s_fb++ < 60U)
        l_info("VRAMTRACK glFramebufferTexture2D att=0x%X tex=%u -> VRAM=%uKB RAM=%uKB",
               (unsigned)attachment, (unsigned)texture,
               (unsigned)(vglMemFree(VGL_MEM_VRAM) / 1024u), (unsigned)(vglMemFree(VGL_MEM_RAM) / 1024u)); }
}

/* Opt-in (ux0:data/pvz2/mipmaps.txt): build mip chains for POT RGBA textures.
 * The engine uploads only level 0, so without this distant surfaces sample the
 * full-res texel = shimmer + wasted GPU texture-cache bandwidth. Trilinear mips
 * are sharper at distance AND cheaper to sample. Opt-in because it adds ~33%
 * VRAM per texture (caught by the RAM fallback pool) and a little upload time. */
static int g_mipmap_gen = -1;
static int mipmap_gen_enabled(void) {
    if (g_mipmap_gen < 0) {
        FILE *f = fopen(DATA_PATH "mipmaps.txt", "r");
        g_mipmap_gen = f ? 1 : 0;
        if (f) fclose(f);
    }
    return g_mipmap_gen;
}
/* Only mipmap textures >= this dim. Small textures (UI, tiny props) barely
 * benefit from mips but still cost a glGenerateMipmap on every area load, which
 * adds to the load hitch. Default 512 = only big surface textures (walls/floors/
 * ground — the ones seen at distance where mips actually help) get the chain.
 * Tunable: mipmap_min.txt (1..4096). */
static int g_mipmap_min = -1;
static int mipmap_min_dim(void) {
    if (g_mipmap_min < 0) {
        g_mipmap_min = 512;
        FILE *f = fopen(DATA_PATH "mipmap_min.txt", "r");
        if (f) { int v = 0; if (fscanf(f, "%d", &v) == 1 && v >= 1 && v <= 4096) g_mipmap_min = v; fclose(f); }
    }
    return g_mipmap_min;
}

/* Minimal PvZ2 glTexImage2D: promote the 16-bit packed formats the PVR driver
 * rejects (4444/565) to RGBA8888, otherwise pass straight through to the driver.
 * Deliberately SKIPS the MCSM-specific tracking/downsampling in
 * glTexImage2D_soloader (below), which crashed on PvZ2's first (1x1 RGBA4444)
 * upload. dynlib maps glTexImage2D here. */
/* Texture IDs whose uncompressed alloc OOM'd even at HALF res -> we gave them a
 * 1x1 placeholder, so glTexSubImage2D must SKIP their fills (else GL_INVALID_OPERATION
 * 0x502). Together with dsamp (half-res retry), this is what lets an OOM'd texture
 * load PROCEED (the engine stops waiting) instead of hanging the loading screen. */
static GLuint s_texfail[DSAMP_SLOTS];
static void texfail_mark(GLuint id) {
    if (!id) return;
    uint32_t h = (id * 2654435761u) & (DSAMP_SLOTS - 1u);
    for (uint32_t i = 0; i < DSAMP_SLOTS; i++) {
        uint32_t s = (h + i) & (DSAMP_SLOTS - 1u);
        if (s_texfail[s] == id) return;
        if (s_texfail[s] == 0) { s_texfail[s] = id; return; }
    }
}
static int texfail_is(GLuint id) {
    if (!id) return 0;
    uint32_t h = (id * 2654435761u) & (DSAMP_SLOTS - 1u);
    for (uint32_t i = 0; i < DSAMP_SLOTS; i++) {
        uint32_t s = (h + i) & (DSAMP_SLOTS - 1u);
        if (s_texfail[s] == id) return 1;
        if (s_texfail[s] == 0) return 0;
    }
    return 0;
}

/* GL_ALPHA (A8) textures: PvZ2's alpha masks for ETC1 colour atlases and its
 * font glyph coverage. They are stored natively by default: the pinned vitaGL
 * allocates A8 at one byte per pixel (8-pixel aligned pitch), samples it as
 * SCE_GXM_TEXTURE_FORMAT_U8_R111 = (1,1,1,a), and copies A8 sub-image rows
 * directly. That samples exactly like the old RGBA expansion below at a
 * quarter of its memory, and large masks keep full resolution instead of
 * being halved to fit.
 *
 * The expansion is kept behind userdata/alpha_rgba.txt. It worked around an
 * early-port vitaGL build whose large A8 allocations broke its heap
 * accounting: storage is RGBA8 and every A8 fill becomes (255,255,255,a),
 * halving masks of 1024+ pixels. Its textures are tracked in s_alpha8. */
static int alpha8_expand_enabled(void) {
    static int cached = -1;
    if (cached < 0) {
        cached = file_exists(DATA_PATH "alpha_rgba.txt");
        if (cached) telemetry_log("TEXTURE", "A8 masks expanded to RGBA8 by alpha_rgba.txt");
    }
    return cached;
}
static GLuint s_alpha8[DSAMP_SLOTS];
static void alpha8_mark(GLuint id) {
    if (!id) return;
    uint32_t h = (id * 2654435761u) & (DSAMP_SLOTS - 1u);
    for (uint32_t i = 0; i < DSAMP_SLOTS; i++) {
        uint32_t s = (h + i) & (DSAMP_SLOTS - 1u);
        if (s_alpha8[s] == id) return;
        if (s_alpha8[s] == 0) { s_alpha8[s] = id; return; }
    }
}
static int alpha8_is(GLuint id) {
    if (!id) return 0;
    uint32_t h = (id * 2654435761u) & (DSAMP_SLOTS - 1u);
    for (uint32_t i = 0; i < DSAMP_SLOTS; i++) {
        uint32_t s = (h + i) & (DSAMP_SLOTS - 1u);
        if (s_alpha8[s] == id) return 1;
        if (s_alpha8[s] == 0) return 0;
    }
    return 0;
}
/* RGBA4444, RGB565 and RGBA5551 images are stored natively at 2 bytes per
 * pixel: vitaGL maps them to SCE_GXM_TEXTURE_FORMAT_U4U4U4U4_RGBA,
 * U5U6U5_RGB and U5U5U5U1_RGBA, the GL bit layouts. That samples the values
 * the old RGBA8 expansion produced, at half its memory and with no CPU
 * conversion or heap copy per upload.
 *
 * vitaGL copies any sub-image into such storage byte for byte, as if it had
 * the storage's own layout. Fills of another format are therefore packed to
 * that layout first (the RGBA4/RGB565 quantization GLES applies) or rejected,
 * never handed over raw. Storage created without data stays RGBA8: it can
 * become a render target, and RC12 validated that path. The RGBA8 expansion
 * for images with data returns with userdata/packed_rgba.txt. */
static int packed_expand_enabled(void) {
    static int cached = -1;
    if (cached < 0) {
        cached = file_exists(DATA_PATH "packed_rgba.txt");
        if (cached) telemetry_log("TEXTURE", "16-bit textures expanded to RGBA8 by packed_rgba.txt");
    }
    return cached;
}
/* The GL type matching the bound texture's native 16-bit storage, else 0. */
static GLenum packed_storage_type(GLenum target) {
    if (target != GL_TEXTURE_2D) return 0;
    SceGxmTexture *gxm = vglGetGxmTexture(target);
    if (!gxm || !sceGxmTextureGetData(gxm)) return 0;
    switch ((uint32_t)sceGxmTextureGetFormat(gxm)) {
    case (uint32_t)SCE_GXM_TEXTURE_FORMAT_U4U4U4U4_RGBA: return GL_UNSIGNED_SHORT_4_4_4_4;
    case (uint32_t)SCE_GXM_TEXTURE_FORMAT_U5U6U5_RGB: return GL_UNSIGNED_SHORT_5_6_5;
    case (uint32_t)SCE_GXM_TEXTURE_FORMAT_U5U5U5U1_RGBA: return GL_UNSIGNED_SHORT_5_5_5_1;
    default: return 0;
    }
}
static GLenum packed_type_format(GLenum type) {
    return type == GL_UNSIGNED_SHORT_5_6_5 ? GL_RGB : GL_RGBA;
}
/* RGBA8 pixels to the GL bit layout of a 16-bit type, rounding each channel
 * to the nearest level (exactly inverting the expansion used on upload). */
static uint8_t *pack_rgba8888(const uint8_t *src, GLsizei width, GLsizei height, GLenum type) {
    size_t bytes = 0;
    if (!src || !rgba8888_byte_count(width, height, &bytes)) return NULL;
    const size_t count = bytes / 4u;
    uint16_t *dst = malloc(count * 2u);
    if (!dst) return NULL;
#define PACK_LEVEL(c, max) ((((unsigned)(c)) * (max) + 127u) / 255u)
    for (size_t i = 0; i < count; ++i, src += 4) {
        if (type == GL_UNSIGNED_SHORT_4_4_4_4)
            dst[i] = (uint16_t)(PACK_LEVEL(src[0], 15u) << 12 | PACK_LEVEL(src[1], 15u) << 8 |
                                PACK_LEVEL(src[2], 15u) << 4 | PACK_LEVEL(src[3], 15u));
        else if (type == GL_UNSIGNED_SHORT_5_6_5)
            dst[i] = (uint16_t)(PACK_LEVEL(src[0], 31u) << 11 | PACK_LEVEL(src[1], 63u) << 5 |
                                PACK_LEVEL(src[2], 31u));
        else
            dst[i] = (uint16_t)(PACK_LEVEL(src[0], 31u) << 11 | PACK_LEVEL(src[1], 31u) << 6 |
                                PACK_LEVEL(src[2], 31u) << 1 | PACK_LEVEL(src[3], 1u));
    }
#undef PACK_LEVEL
    return (uint8_t *)dst;
}
static void texture_marks_reset(GLuint id) {
    texture_marks_remove(s_dsamp, DSAMP_SLOTS, id);
    texture_marks_remove(s_alpha8, DSAMP_SLOTS, id);
    texture_marks_remove(s_texfail, DSAMP_SLOTS, id);
}
void glDeleteTextures_soloader(GLsizei n, const GLuint *textures) {
    if (textures) for (GLsizei i = 0; i < n; ++i) {
        texture_marks_reset(textures[i]);
        for (unsigned u = 0; u < GL_DIAG_TEX_UNIT_CAP; ++u)
            if (g_diag_bound_texture_2d[u] == textures[i]) g_diag_bound_texture_2d[u] = 0;
        if (s_texlru_bound == textures[i]) s_texlru_bound = 0;
    }
    glDeleteTextures(n, textures);
}
static void texture_error(GLenum err, GLsizei width, GLsizei height) {
    static unsigned reported;
    if (err && reported++ < 24)
        telemetry_log("TEXTURE", "upload err=0x%x id=%u size=%dx%d free KiB vram=%u ram=%u",
                      (unsigned)err, s_texlru_bound, width, height,
                      (unsigned)(vglMemFree(VGL_MEM_VRAM)/1024),
                      (unsigned)(vglMemFree(VGL_MEM_RAM)/1024));
}

static void texture_placeholder(GLenum target, int width, int height) {
    static const uint8_t pixel[4] = {0, 0, 0, 255};
    (void)drain_gl_errors_limited();
    glTexImage2D(target, 0, GL_RGBA, 1, 1, 0, GL_RGBA, GL_UNSIGNED_BYTE, pixel);
    GLenum error = glGetError();
    if (error != GL_NO_ERROR)
        fatal_error("Graphics memory is exhausted. Close and relaunch the game.\n"
                    "Keep userdata/loader.log for support.\nTexture: %dx%d (0x%x)", width, height, error);
    texture_marks_reset(s_texlru_bound);
    texfail_mark(s_texlru_bound);
    force_complete_filter(target);
    telemetry_log("TEXTURE_RECOVERY", "id=%u original=%dx%d placeholder=1x1; later fills disabled",
                  s_texlru_bound, width, height);
}

static void glTexImage2D_pvz2_impl(GLenum target, GLint level, GLint internalformat,
                       GLsizei width, GLsizei height, GLint border,
                       GLenum format, GLenum type, const void *pixels) {
    texture_sync_upload_binding(target);
    if (level == 0 && target == GL_TEXTURE_2D) texture_marks_reset(s_texlru_bound);
    /* This is the imported entry point. The same guard in the old unused
     * glTexImage2D_soloader did not protect actual game uploads. */
    if (target == GL_TEXTURE_2D && level > 0 &&
        (dsamp_is(s_texlru_bound) || texfail_is(s_texlru_bound))) return;
    static unsigned int s_count = 0;
    if (++s_count <= 300)
        l_info("UPLOAD glTexImage2D #%u %dx%d ifmt=0x%X fmt=0x%X type=0x%X data=%p",
               s_count, (int)width, (int)height, (unsigned)internalformat,
               (unsigned)format, (unsigned)type, pixels);

    /* Native A8 storage (see alpha8_expand_enabled). Sub-image fills reach
     * vitaGL's direct A8 row copy because these textures are not in s_alpha8. */
    if (target == GL_TEXTURE_2D && !alpha8_is(s_texlru_bound) && !alpha8_expand_enabled() &&
        (format == GL_ALPHA || internalformat == GL_ALPHA) && type == GL_UNSIGNED_BYTE) {
        (void)drain_gl_errors_limited();
        glTexImage2D(target, level, GL_ALPHA, width, height, border, GL_ALPHA, GL_UNSIGNED_BYTE, pixels);
        GLenum ae = glGetError();
        texture_error(ae, width, height);
        if (ae != GL_NO_ERROR) {
            if (level == 0) texture_placeholder(target, width, height);
            return;
        }
        force_complete_filter(target);
        return;
    }

    /* Optional A8 -> RGBA8 expansion; mark the texture so glTexSubImage2D
     * fills expand their A8 data too. */
    if (target == GL_TEXTURE_2D && (level == 0 || alpha8_is(s_texlru_bound)) &&
        (format == GL_ALPHA || internalformat == GL_ALPHA) && type == GL_UNSIGNED_BYTE) {
        alpha8_mark((GLuint)s_texlru_bound);
        /* Expanding A8->RGBA is 4x the memory; for large atlases that bloats
         * vitaGL's GPU pool until it NULL-allocs a vertex gather -> draw crash.
         * Halve large ones so the footprint nets back to ~A8 (correct alpha, a bit
         * blurry). dsamp_mark makes glTexSubImage2D_soloader convert and halve
         * its A8 fills in a single pass to match the half-size RGBA storage. */
        int ds = level == 0 && width >= 2 && height >= 2 && (width >= 1024 || height >= 1024);
        int aw = ds ? (width >> 1) : width;
        int ah = ds ? (height >> 1) : height;
        uint8_t *rgba = NULL;
        if (pixels) {
            rgba = pvz2_pixels_convert(pixels, width, height,
                                      ds ? PVZ2_ALPHA_HALF : PVZ2_ALPHA_RGBA);
            if (!rgba) {
                texture_error(GL_OUT_OF_MEMORY, width, height);
                if (level == 0) texture_placeholder(target, width, height);
                return;
            }
        }
        if (ds) dsamp_mark((GLuint)s_texlru_bound);
        (void)drain_gl_errors_limited();
        glTexImage2D(target, level, GL_RGBA, aw, ah, border,
                     GL_RGBA, GL_UNSIGNED_BYTE, pixels ? (const void *)rgba : NULL);
        GLenum ae = glGetError();
        texture_error(ae, width, height);
        if (ae != GL_NO_ERROR) {
            free(rgba);
            if (level == 0) texture_placeholder(target, width, height);
            return;
        }
        { static unsigned s = 0; if (s++ < 40) l_info("glTexImage2D GL_ALPHA->RGBA %dx%d->%dx%d tex=%u data=%p err=0x%X VRAM=%uKB",
              width, height, aw, ah, (unsigned)s_texlru_bound, pixels, (unsigned)ae, (unsigned)(vglMemFree(VGL_MEM_VRAM) / 1024u)); }
        force_complete_filter(target);
        free(rgba);
        return;
    }

    if ((format == GL_RGBA && type == GL_UNSIGNED_SHORT_4_4_4_4) ||
        (format == GL_RGB && type == GL_UNSIGNED_SHORT_5_6_5)) {
        /* Native 16-bit storage (see packed_storage_type). Mip levels follow
         * the base level's storage; large art short of memory takes the RGBA8
         * route below, which halves it. */
        const int large = level == 0 ? texture_large_decision(width, height, 2u) : -1;
        if (pixels && target == GL_TEXTURE_2D && !packed_expand_enabled() &&
            (level == 0 ? large <= 0 : packed_storage_type(target) == type)) {
            (void)drain_gl_errors_limited();
            glTexImage2D(target, level, (GLint)format, width, height, border, format, type, pixels);
            GLenum pe = glGetError();
            texture_error(pe, width, height);
            if (pe == GL_NO_ERROR) {
                if (large == 0) ++pvz2_large_full;
                ++pvz2_tex16_native;
                force_complete_filter(target);
                return;
            }
            if (level > 0) return;
            /* The RGBA8 route retries at half size or leaves a placeholder. */
        }
        uint8_t *conv = pixels ? (format == GL_RGBA
            ? convert_rgba4444_to_rgba8888((const uint16_t *)pixels, width, height)
            : convert_rgb565_to_rgba8888((const uint16_t *)pixels, width, height)) : NULL;
        if (!pixels) {
            /* Allocate the same RGBA8 storage used for data-bearing uploads.
             * VitaGL's packed storage path does not translate later RGBA8 fills. */
            glTexImage2D_pvz2_impl(target, level, GL_RGBA, width, height, border,
                                 GL_RGBA, GL_UNSIGNED_BYTE, NULL);
            return;
        }
        if (conv) {
            glTexImage2D_pvz2_impl(target, level, GL_RGBA, width, height, border,
                                 GL_RGBA, GL_UNSIGNED_BYTE, conv);
            free(conv);
            return;
        }
        texture_error(GL_OUT_OF_MEMORY, width, height);
        if (level == 0 && target == GL_TEXTURE_2D) {
            texture_placeholder(target, width, height);
        }
        return;
    }
    /* PROACTIVE downsample (2026-07-06, vitaGL GPU-pool pressure): the crash is
     * vitaGL's per-draw vertex alloc (gpu_alloc_mapped_aligned) returning NULL ->
     * memcpy data-abort, i.e. the GPU pool is EXHAUSTED. Individual texture
     * uploads all succeed (err=0), so the reactive OOM path below never fires —
     * the pool drains CUMULATIVELY (textures + render targets) until a draw tips
     * it over. PvZ2's big RGBA art atlases (1024²+) are the bulk of sampled-tex
     * VRAM; the engine samples with normalized UVs so a half-res copy renders
     * ~identically. Halve them UP FRONT (only DATA-BEARING RGBA8888 = definitely
     * sampled art, never a render target — data=NULL textures are left full-size)
     * to leave headroom for render targets + vertex streaming. dsamp_mark makes
     * glTexSubImage2D_soloader auto-halve any later fills. Tunable: tex_full.txt
     * disables; tex_dsamp_min.txt sets min dim (default 1024). */
    if (level == 0 && target == 0x0DE1 && pixels &&
        format == GL_RGBA && type == GL_UNSIGNED_BYTE) {
        if (texture_reduce_dimensions(width, height)) {
            uint8_t *half = downsample_rgba8888_2x((const uint8_t *)pixels, width, height);
            if (half) {
                (void)drain_gl_errors_limited();
                glTexImage2D(target, level, internalformat, width >> 1, height >> 1, border,
                             format, type, half);
                if (glGetError() == GL_NO_ERROR) {
                    dsamp_mark((GLuint)s_texlru_bound);
                    force_complete_filter(target);
                    static unsigned int s = 0;
                    if (s++ < 32U) l_info("glTexImage2D PROACTIVE halve %dx%d->%dx%d tex=%u VRAM=%uKB",
                                          width, height, width >> 1, height >> 1, (unsigned)s_texlru_bound,
                                          (unsigned)(vglMemFree(VGL_MEM_VRAM) / 1024u));
                    free(half);
                    return;
                }
                free(half);
                /* A failed smaller allocation must not trigger an even larger
                 * full-resolution retry and another cycle of memory pressure. */
                texture_placeholder(target, width, height);
                return;
            }
        }
    }
    (void)drain_gl_errors_limited();
    glTexImage2D(target, level, internalformat, width, height, border, format, type, pixels);
    GLenum e = glGetError();
    texture_error(e, width, height);
    static unsigned image_errors;
    if (e && image_errors++ < 16)
        telemetry_log("TEXTURE_IMAGE", "id=%u level=%d size=%dx%d format=0x%x type=0x%x data=%d error=0x%x",
            s_texlru_bound, level, width, height, format, type, pixels != NULL, e);
    { static unsigned int s_vr = 0; if (s_vr++ < 120U && width >= 256 && height >= 256)
        l_info("VRAMTRACK glTexImage2D %dx%d ifmt=0x%X data=%p -> err=0x%X VRAM=%uKB RAM=%uKB",
               width, height, (unsigned)internalformat, pixels, (unsigned)e,
               (unsigned)(vglMemFree(VGL_MEM_VRAM) / 1024u), (unsigned)(vglMemFree(VGL_MEM_RAM) / 1024u)); }
    /* NULL defines storage that may become a render target. Its dimensions must
     * continue matching the game's viewport and depth/stencil attachments. */
    if (e == GL_OUT_OF_MEMORY && !pixels && level == 0 && target == GL_TEXTURE_2D)
        fatal_error("Not enough graphics memory for this scene. Close and relaunch the game.\n"
                    "Keep userdata/loader.log for support.\nTexture: %dx%d", width, height);
    /* A sampled image can retry once at half resolution. Never label an empty
     * allocation as a recovered image when CPU conversion itself failed. */
    if (e == 0x0505 /*GL_OUT_OF_MEMORY*/ && level == 0 && target == 0x0DE1 &&
        width >= 64 && height >= 64 && format == GL_RGBA && type == GL_UNSIGNED_BYTE) {
        (void)drain_gl_errors_limited();
        uint8_t *half = downsample_rgba8888_2x((const uint8_t *)pixels, width, height);
        if (!half) {
            texture_placeholder(target, width, height);
            return;
        }
        glTexImage2D(target, level, internalformat, width >> 1, height >> 1, border,
                     format, type, pixels ? (const void *)half : NULL);
        if (glGetError() == GL_NO_ERROR) {
            dsamp_mark((GLuint)s_texlru_bound);
            force_complete_filter(target);
            static unsigned int s = 0;
            if (s++ < 24U) l_warn("glTexImage2D OOM: halved %dx%d->%dx%d tex=%u (dsamp) — art may blur",
                                  width, height, width >> 1, height >> 1, (unsigned)s_texlru_bound);
        } else {
            texture_placeholder(target, width, height);
        }
        free(half);
    }
}

void glTexImage2D_soloader(GLenum target, GLint level, GLint internalformat,
                           GLsizei width, GLsizei height, GLint border,
                           GLenum format, GLenum type, const void *pixels) {
    texture_sync_upload_binding(target);
    if (level == 0 && target == GL_TEXTURE_2D) texture_marks_reset(s_texlru_bound);
    static unsigned int s_count = 0;
    s_count++;
    if (s_count <= 300) l_info("UPLOAD glTexImage2D #%u %dx%d ifmt=0x%X fmt=0x%X type=0x%X data=%p",
                               s_count, (int)width, (int)height, (unsigned)internalformat, (unsigned)format, (unsigned)type, pixels);

    /* Depth-stencil textures aren't supported by vitaGL -> back them with a
     * renderbuffer so the scene FBO actually gets a depth buffer (see shim note). */
    if ((GLenum)internalformat == GL_DEPTH_STENCIL || format == GL_DEPTH_STENCIL) {
        GLuint rbo = depthtex_make((GLuint)s_texlru_bound, width, height);
        static unsigned int s = 0;
        if (s++ < 16U) {
            l_info("glTexImage2D: depth-stencil tex=%u %dx%d -> renderbuffer %u (vitaGL has no depth textures)",
                   (unsigned)s_texlru_bound, width, height, (unsigned)rbo);
        }
        return;
    }

    /* Drop mip levels >0 ONLY for textures we downsampled — their level 0 is now
     * 512² so a later 512² level 1 would be an invalid (over-large) mip. For
     * normal textures, KEEP their mips: dropping them here left the engine's
     * later glTexSubImage2D(level=N) targeting a non-existent level -> 795
     * GL_INVALID_OPERATION (0x502) errors that leaked driver texture-op slots
     * and ultimately caused the OOM. (MIN_FILTER is pinned LINEAR regardless.) */
    if (level > 0 && dsamp_is((GLuint)s_texlru_bound)) {
        return;
    }

    if (level == 0) {
        gl_tex_mark_pot((GLuint)s_texlru_bound, width, height);
    }
    mcsm_scene_load_tick(); /* keep the loading screen alive during scene loads */

    const GLenum orig_internalformat = (GLenum)internalformat;
    const GLenum orig_format = format;
    GLenum upload_internalformat = normalize_texture_internalformat(orig_internalformat);
    GLenum upload_format = format;
    GLenum upload_type = type;
    const void *upload_pixels = pixels;
    uint8_t *converted = NULL;
    int zero_storage = 0;

    /* PVR rejects some 16-bit Android texture storage/upload combinations.
     * Promote them to RGBA8888 before they reach the driver. */
    if (format == GL_BGRA_EXT && type == GL_UNSIGNED_BYTE) {
        upload_internalformat = GL_RGBA;
        upload_format = GL_RGBA;
        if (pixels) {
            converted = convert_bgra_to_rgba((const uint8_t *)pixels, width, height);
            if (converted) {
                upload_pixels = converted;
            } else {
                l_warn("glTexImage2D BGRA conversion failed size=%dx%d; uploading as GL_RGBA with original pointer.", width, height);
            }
        }
    }
#ifdef USE_PVR_PSP2
    /* PVR-only: 16-bit 565/4444 must be promoted to RGBA8888. vitaGL/GXM accept
     * U5U6U5 and U4U4U4U4 natively, so for vitaGL we skip this entirely — saves
     * the per-texture CPU convert + halves memory/bandwidth, and avoids any
     * channel-order corruption on font/UI textures. */
    else if (format == GL_RGB && type == GL_UNSIGNED_SHORT_5_6_5) {
        upload_internalformat = GL_RGBA;
        upload_format = GL_RGBA;
        if (pixels) {
            upload_type = GL_UNSIGNED_BYTE;
            converted = convert_rgb565_to_rgba8888((const uint16_t *)pixels, width, height);
            if (converted) {
                upload_pixels = converted;
            } else {
                upload_internalformat = normalize_texture_internalformat(orig_internalformat);
                upload_format = orig_format;
                upload_type = type;
                l_warn("glTexImage2D RGB565 conversion failed size=%dx%d; uploading original 16-bit data.", width, height);
            }
        } else if (width > 0 && height > 0) {
            converted = alloc_zero_rgba8888(width, height);
            if (converted) {
                upload_type = GL_UNSIGNED_BYTE;
                upload_pixels = converted;
                zero_storage = 1;
            } else {
                upload_internalformat = normalize_texture_internalformat(orig_internalformat);
                upload_format = orig_format;
                upload_type = type;
                l_warn("glTexImage2D RGB565 zero-storage allocation failed size=%dx%d; trying driver storage path.", width, height);
            }
        }
    } else if (format == GL_RGBA && type == GL_UNSIGNED_SHORT_4_4_4_4) {
        upload_internalformat = GL_RGBA;
        upload_format = GL_RGBA;
        if (pixels) {
            upload_type = GL_UNSIGNED_BYTE;
            converted = convert_rgba4444_to_rgba8888((const uint16_t *)pixels, width, height);
            if (converted) {
                upload_pixels = converted;
            } else {
                upload_type = type;
                l_warn("glTexImage2D RGBA4444 conversion failed size=%dx%d; uploading original 16-bit data.", width, height);
            }
        } else if (width > 0 && height > 0) {
            converted = alloc_zero_rgba8888(width, height);
            if (converted) {
                upload_type = GL_UNSIGNED_BYTE;
                upload_pixels = converted;
                zero_storage = 1;
            }
            if (!zero_storage) {
                l_warn("glTexImage2D RGBA4444 zero-storage allocation failed size=%dx%d; trying driver storage path.", width, height);
            }
        }
    }
#endif

    GLenum pre_err = drain_gl_errors_limited();
    /* Halve large RGBA8888 art (>=1024²) — the dominant GPU consumer. Normalized
     * UVs make the half-res copy render the same. These are allocated with
     * data=NULL then filled by glTexSubImage2D, so mark the texture id (dsamp) and
     * halve the allocation here; the sub-image path downsamples to match.
     * NOTE: lowering this to 512² to relieve CDRAM CORRUPTED rendering (black menu
     * + GPUCRASH) — 512² catches render-targets / mip-sampled 3D textures that
     * can't be safely halved. Keep 1024² (only large 2D art is halved). The CDRAM
     * exhaustion from the diorama must be solved another way (skip diorama / extra
     * memory), NOT by widening downsample.
     *
     * NOTE 2026-07-03: RAISED 1024->2048. Halving every 1024² texture is the
     * SOURCE of the blurry 3D look the user reported (wood grain / brick / mine
     * tracks smeared). VRAM keeps ~34MB headroom all session and we now hand
     * vitaGL a ~32MB RAM fallback pool (see ram_reserve_mb), so 1024² art can stay
     * full-res: it fits VRAM, and any overflow lands in RAM instead of corrupting
     * CDRAM. Only truly huge 2048²+ art (16MB each) is still halved. Tunable via
     * downsample_min.txt — set 1024 to restore old behavior if a scene regresses. */
    int dsamp_min_dim = 2048;
    {
        FILE *df = fopen(DATA_PATH "downsample_min.txt", "r");
        if (df) {
            int v = 0;
            if (fscanf(df, "%d", &v) == 1 && (v == 512 || v == 1024 || v == 2048 || v == 4096)) {
                dsamp_min_dim = v;
            }
            fclose(df);
        }
    }
    uint8_t *downsampled = NULL;
    if (level == 0 && width >= dsamp_min_dim && height >= dsamp_min_dim &&
        upload_type == GL_UNSIGNED_BYTE && upload_format == GL_RGBA) {
        int proceed = 1;
        if (upload_pixels) {
            downsampled = downsample_rgba8888_2x((const uint8_t *)upload_pixels, width, height);
            if (downsampled) upload_pixels = downsampled; else proceed = 0;
        }
        if (proceed) {
            dsamp_mark((GLuint)s_texlru_bound);
            static unsigned int s_ds = 0;
            if (s_ds++ < 16U) {
                l_info("glTexImage2D: halve %dx%d RGBA -> %dx%d tex=%u %s",
                       width, height, width >> 1, height >> 1,
                       (unsigned)s_texlru_bound, upload_pixels ? "(+data)" : "(alloc)");
            }
            width >>= 1;
            height >>= 1;
        }
    }
    GLint tlru_bound = (level == 0) ? (GLint)s_texlru_bound : 0;
    GLsizei tlru_bytes = (GLsizei)((long)width * (long)height * 4L); /* RGBA8888 (post-downsample) */
    GLint old_unpack_align = push_unpack_alignment_one();
    texlru_before_upload(tlru_bound, tlru_bytes);
    glTexImage2D(target,
                 level,
                 (GLint)upload_internalformat,
                 width,
                 height,
                 border,
                 upload_format,
                 upload_type,
                 upload_pixels);
    GLenum err = glGetError();
    texlru_after_upload(tlru_bound, tlru_bytes, err);
    pop_unpack_alignment(old_unpack_align);
    force_complete_filter(target);

    /* Build a mip chain for POT RGBA8888 textures (opt-in) and switch to
     * trilinear. Guards: level 0, GL_TEXTURE_2D, RGBA8888, both dims power-of-two,
     * clean upload. NPOT / compressed / failed uploads keep flat GL_LINEAR. */
    if (level == 0 && target == 0x0DE1 /*GL_TEXTURE_2D*/ && err == GL_NO_ERROR &&
        upload_format == GL_RGBA && upload_type == GL_UNSIGNED_BYTE &&
        width >= mipmap_min_dim() && height >= mipmap_min_dim() &&
        (width & (width - 1)) == 0 && (height & (height - 1)) == 0 &&
        mipmap_gen_enabled()) {
        glGenerateMipmap(target);
        if (glGetError() == GL_NO_ERROR) {
            glTexParameteri(target, 0x2801 /*GL_TEXTURE_MIN_FILTER*/, 0x2703 /*GL_LINEAR_MIPMAP_LINEAR*/);
            static unsigned int s_mip = 0;
            if (s_mip++ < 12U)
                l_info("glTexImage2D: mipmaps built %dx%d tex=%u -> trilinear", width, height, (unsigned)s_texlru_bound);
        }
        (void)drain_gl_errors_limited();
    }

    if (texture_upload_should_log(s_count, err) ||
        pre_err != GL_NO_ERROR ||
        ((orig_internalformat != upload_internalformat ||
          orig_format != upload_format ||
          type != upload_type ||
          zero_storage) && gl_verbose_diag_enabled())) {
        l_info("glTexImage2D #%u target=0x%X level=%d ifmt=0x%X->0x%X fmt=0x%X->0x%X type=0x%X->0x%X size=%dx%d border=%d data=%p conv=%d zero=%d pre=0x%X err=0x%X",
               s_count,
               (unsigned)target,
               level,
               (unsigned)orig_internalformat,
               (unsigned)upload_internalformat,
               (unsigned)orig_format,
               (unsigned)upload_format,
               (unsigned)type,
               (unsigned)upload_type,
               width,
               height,
               border,
               pixels,
               converted != NULL && !zero_storage,
               zero_storage,
               (unsigned)pre_err,
               (unsigned)err);
    }

    free(converted);
    free(downsampled);
}

void glTexSubImage2D_soloader(GLenum target, GLint level, GLint xoffset,
                              GLint yoffset, GLsizei width, GLsizei height,
                              GLenum format, GLenum type, const void *pixels) {
    texture_sync_upload_binding(target);
    static unsigned int s_count = 0;
    s_count++;

    /* Texture whose storage OOM'd down to a 1x1 placeholder (glTexImage2D_pvz2):
     * skip ALL fills — a sub-image into 1x1 would GL_INVALID_OPERATION (0x502) and
     * re-hang the engine's load-complete wait. */
    if (texfail_is((GLuint)s_texlru_bound)) return;

    /* For downsampled textures we dropped level>0 in glTexImage2D, so drop their
     * level>0 sub-image fills too (the level doesn't exist). Normal textures keep
     * all levels — do NOT blanket-drop, that caused 795 0x502 errors. */
    if (level > 0 && dsamp_is((GLuint)s_texlru_bound)) {
        return;
    }
    /* dsamp texture = half-res storage: a fill thinner than 2px in either dim can't
     * be cleanly halved and would land out-of-bounds on the smaller texture -> skip
     * it (loses a 1px seam; the >=2 fills below are downsampled + region-halved). */
    if (level == 0 && dsamp_is((GLuint)s_texlru_bound) && (width < 2 || height < 2)) {
        return;
    }

    const GLenum orig_format = format;
    GLenum upload_format = format;
    GLenum upload_type = type;
    const void *upload_pixels = pixels;
    uint8_t *converted = NULL;
    const GLenum stored16 = packed_storage_type(target);

    if (stored16 && type == stored16 && format == packed_type_format(stored16)) {
        /* Same layout as the native 16-bit storage: vitaGL copies the rows. */
    } else if (format == GL_BGRA_EXT && type == GL_UNSIGNED_BYTE) {
        upload_format = GL_RGBA;
        converted = convert_bgra_to_rgba((const uint8_t *)pixels, width, height);
        if (converted) {
            upload_pixels = converted;
        } else if (pixels) {
            texture_error(GL_OUT_OF_MEMORY, width, height);
            return;
        }
    }
    /* Match the RGBA8 storage chosen by the actual image-upload wrapper. */
    else if (format == GL_RGB && type == GL_UNSIGNED_SHORT_5_6_5) {
        upload_format = GL_RGBA;
        upload_type = GL_UNSIGNED_BYTE;
        converted = convert_rgb565_to_rgba8888((const uint16_t *)pixels, width, height);
        if (converted) {
            upload_pixels = converted;
        } else if (pixels) {
            texture_error(GL_OUT_OF_MEMORY, width, height);
            return;
        }
    } else if (format == GL_RGBA && type == GL_UNSIGNED_SHORT_4_4_4_4) {
        upload_format = GL_RGBA;
        upload_type = GL_UNSIGNED_BYTE;
        converted = convert_rgba4444_to_rgba8888((const uint16_t *)pixels, width, height);
        if (converted) {
            upload_pixels = converted;
        } else if (pixels) {
            texture_error(GL_OUT_OF_MEMORY, width, height);
            return;
        }
    }

    int alpha_halved = 0;
    /* alpha8 texture (allocated as RGBA8 in glTexImage2D_pvz2): expand the A8 fill
     * to RGBA8 (white + alpha) so it matches the RGBA storage. */
    if (format == GL_ALPHA && type == GL_UNSIGNED_BYTE && alpha8_is((GLuint)s_texlru_bound)) {
        alpha_halved = level == 0 && dsamp_is(s_texlru_bound);
        uint8_t *ax = pvz2_pixels_convert(pixels, width, height,
                                        alpha_halved ? PVZ2_ALPHA_HALF : PVZ2_ALPHA_RGBA);
        if (!ax) {
            texture_error(GL_OUT_OF_MEMORY, width, height);
            free(converted);
            return;
        }
        if (ax) {
            upload_format = GL_RGBA;
            upload_type = GL_UNSIGNED_BYTE;
            upload_pixels = ax;
            free(converted);   /* in case a prior branch set it (won't for A8) */
            converted = ax;
        }
    }

    /* Any other fill of native 16-bit storage must arrive in its layout. */
    if (stored16 && (upload_type != stored16 || upload_format != packed_type_format(stored16))) {
        uint8_t *packed = upload_format == GL_RGBA && upload_type == GL_UNSIGNED_BYTE
            ? pack_rgba8888((const uint8_t *)upload_pixels, width, height, stored16) : NULL;
        if (!packed) {
            texture_error(upload_pixels && upload_format == GL_RGBA && upload_type == GL_UNSIGNED_BYTE
                          ? GL_OUT_OF_MEMORY : GL_INVALID_OPERATION, width, height);
            free(converted);
            return;
        }
        free(converted);
        converted = packed;
        upload_pixels = packed;
        upload_format = packed_type_format(stored16);
        upload_type = stored16;
    }

    /* If glTexImage2D halved this texture's storage, downsample the sub-image
     * data and halve its region so it matches the 512² allocation. */
    uint8_t *sub_ds = NULL;
    if (alpha_halved) {
        xoffset >>= 1; yoffset >>= 1; width >>= 1; height >>= 1;
    } else if (level == 0 && upload_type == GL_UNSIGNED_BYTE && upload_format == GL_RGBA &&
        upload_pixels && width >= 2 && height >= 2 && dsamp_is((GLuint)s_texlru_bound)) {
        sub_ds = downsample_rgba8888_2x((const uint8_t *)upload_pixels, width, height);
        if (!sub_ds) {
            texture_error(GL_OUT_OF_MEMORY, width, height);
            free(converted);
            return;
        }
        if (sub_ds) {
            upload_pixels = sub_ds;
            xoffset >>= 1;
            yoffset >>= 1;
            width  >>= 1;
            height >>= 1;
        }
    }

    GLenum pre_err = drain_gl_errors_limited();
    GLint old_unpack_align = push_unpack_alignment_one();
    glTexSubImage2D(target,
                    level,
                    xoffset,
                    yoffset,
                    width,
                    height,
                    upload_format,
                    upload_type,
                    upload_pixels);
    GLenum err = glGetError();
    pop_unpack_alignment(old_unpack_align);
    texture_error(err, width, height);
    static unsigned sub_errors;
    if (err && sub_errors++ < 16) telemetry_log("TEXTURE_SUB", "id=%u level=%d xy=%d,%d size=%dx%d format=0x%x type=0x%x error=0x%x",
        s_texlru_bound, level, xoffset, yoffset, width, height, upload_format, upload_type, err);
    force_complete_filter(target);
    free(sub_ds);

    if (texture_upload_should_log(s_count, err) ||
        pre_err != GL_NO_ERROR ||
        ((orig_format != upload_format || type != upload_type) && gl_verbose_diag_enabled())) {
        l_info("glTexSubImage2D #%u target=0x%X level=%d xy=%d,%d fmt=0x%X->0x%X type=0x%X->0x%X size=%dx%d data=%p conv=%d pre=0x%X err=0x%X",
               s_count,
               (unsigned)target,
               level,
               xoffset,
               yoffset,
               (unsigned)orig_format,
               (unsigned)upload_format,
               (unsigned)type,
               (unsigned)upload_type,
               width,
               height,
               pixels,
               converted != NULL,
               (unsigned)pre_err,
               (unsigned)err);
    }

    free(converted);
}

static int uniform_scalar_should_skip(const char *name, GLint location) {
    if (location >= 0) {
        return 0;
    }
    static unsigned s_logged = 0;
    if (s_logged++ < 16U) {
        l_info("%s skipped invalid location=%d", name, location);
    }
    return 1;
}

static int uniform_vector_should_skip(const char *name, GLint location, GLsizei count, const void *value) {
    if (location >= 0 && count > 0 && value) {
        return 0;
    }
    static unsigned s_logged = 0;
    if (s_logged++ < 32U) {
        l_info("%s skipped location=%d count=%d value=%p", name, location, count, value);
    }
    return 1;
}

void glUniform1f_soloader(GLint location, GLfloat v0) {
    if (uniform_scalar_should_skip("glUniform1f", location)) return;
    sprite_uniforms_other(location, 1);
    glUniform1f(location, v0);
}

void glUniform1fv_soloader(GLint location, GLsizei count, const GLfloat *value) {
    if (uniform_vector_should_skip("glUniform1fv", location, count, value)) return;
    sprite_uniforms_other(location, count);
    glUniform1fv(location, count, value);
}

void glUniform1i_soloader(GLint location, GLint v0) {
    static unsigned int s_count = 0;
    s_count++;
    if (uniform_scalar_should_skip("glUniform1i", location)) return;
    if (sprite_uniform_same(location, 1, &v0)) return;

#if MCSM_FAST_FINAL_RUNTIME
    glUniform1i(location, v0);
    (void)s_count;
#else
    GLenum pre_err = drain_gl_errors_limited();
    GLenum query_err = GL_NO_ERROR;
    GLint program = gl_get_int_for_diag(GL_CURRENT_PROGRAM, &query_err);

    glUniform1i(location, v0);
    GLenum err = glGetError();

    const int sampler_idx = (v0 >= 0 && v0 < GL_DIAG_TEX_UNIT_CAP) ? v0 : -1;
    const GLuint bound_tex = sampler_idx >= 0 ? g_diag_bound_texture_2d[sampler_idx] : 0;
    if (gl_sampler_diag_should_log(s_count, pre_err, err) || query_err != GL_NO_ERROR || sampler_idx < 0) {
        l_info("glUniform1i #%u program=%d loc=%d value=%d bound_tex2d=%u pre=0x%X qerr=0x%X err=0x%X",
               s_count,
               program,
               location,
               v0,
               bound_tex,
               (unsigned)pre_err,
               (unsigned)query_err,
               (unsigned)err);
    }
#endif
}

void glUniform1iv_soloader(GLint location, GLsizei count, const GLint *value) {
    static unsigned int s_count = 0;
    s_count++;
    if (uniform_vector_should_skip("glUniform1iv", location, count, value)) return;
    if (count == 1) { if (sprite_uniform_same(location, 1, value)) return; }
    else sprite_uniforms_begin();

#if MCSM_FAST_FINAL_RUNTIME
    glUniform1iv(location, count, value);
    (void)s_count;
#else
    const GLint first_value = (value && count > 0) ? value[0] : -1;
    GLenum pre_err = drain_gl_errors_limited();
    GLenum query_err = GL_NO_ERROR;
    GLint program = gl_get_int_for_diag(GL_CURRENT_PROGRAM, &query_err);

    glUniform1iv(location, count, value);
    GLenum err = glGetError();

    const int sampler_idx = (first_value >= 0 && first_value < GL_DIAG_TEX_UNIT_CAP) ? first_value : -1;
    const GLuint bound_tex = sampler_idx >= 0 ? g_diag_bound_texture_2d[sampler_idx] : 0;
    if (gl_sampler_diag_should_log(s_count, pre_err, err) || query_err != GL_NO_ERROR || sampler_idx < 0) {
        l_info("glUniform1iv #%u program=%d loc=%d count=%d first=%d bound_tex2d=%u pre=0x%X qerr=0x%X err=0x%X",
               s_count,
               program,
               location,
               count,
               first_value,
               bound_tex,
               (unsigned)pre_err,
               (unsigned)query_err,
               (unsigned)err);
    }
#endif
}

void glUniform2f_soloader(GLint location, GLfloat v0, GLfloat v1) {
    if (uniform_scalar_should_skip("glUniform2f", location)) return;
    sprite_uniforms_other(location, 1);
    glUniform2f(location, v0, v1);
}

void glUniform2fv_soloader(GLint location, GLsizei count, const GLfloat *value) {
    if (uniform_vector_should_skip("glUniform2fv", location, count, value)) return;
    sprite_uniforms_other(location, count);
    glUniform2fv(location, count, value);
}

void glUniform2i_soloader(GLint location, GLint v0, GLint v1) {
    if (uniform_scalar_should_skip("glUniform2i", location)) return;
    sprite_uniforms_other(location, 1);
    glUniform2i(location, v0, v1);
}

void glUniform2iv_soloader(GLint location, GLsizei count, const GLint *value) {
    if (uniform_vector_should_skip("glUniform2iv", location, count, value)) return;
    sprite_uniforms_other(location, count);
    glUniform2iv(location, count, value);
}

void glUniform3f_soloader(GLint location, GLfloat v0, GLfloat v1, GLfloat v2) {
    if (uniform_scalar_should_skip("glUniform3f", location)) return;
    sprite_uniforms_other(location, 1);
    glUniform3f(location, v0, v1, v2);
}

void glUniform3fv_soloader(GLint location, GLsizei count, const GLfloat *value) {
    if (uniform_vector_should_skip("glUniform3fv", location, count, value)) return;
    sprite_uniforms_other(location, count);
    glUniform3fv(location, count, value);
}

void glUniform3i_soloader(GLint location, GLint v0, GLint v1, GLint v2) {
    if (uniform_scalar_should_skip("glUniform3i", location)) return;
    sprite_uniforms_other(location, 1);
    glUniform3i(location, v0, v1, v2);
}

void glUniform3iv_soloader(GLint location, GLsizei count, const GLint *value) {
    if (uniform_vector_should_skip("glUniform3iv", location, count, value)) return;
    sprite_uniforms_other(location, count);
    glUniform3iv(location, count, value);
}

void glUniform4f_soloader(GLint location, GLfloat v0, GLfloat v1, GLfloat v2, GLfloat v3) {
    if (uniform_scalar_should_skip("glUniform4f", location)) return;
    GLfloat value[4] = {v0, v1, v2, v3};
    if (sprite_uniform_same(location, 4, value)) return;
    glUniform4f(location, v0, v1, v2, v3);
}

/* MEGA-LOG: the skinned-character bone palette (U7_0) is uploaded as a big
 * glUniform4fv (count ~84 vec4 = 28 row-major mat4x3 bones). This is the single
 * most important animation signal: it tells us whether the skeleton is actually
 * POSED+ANIMATING or frozen at bind pose (identity). For each big upload, scan
 * all bones for max deviation from identity (diagonal at floats 0,5,10 of each
 * 12-float bone) and whether the palette changes between frames.
 *   maxdev~0 + nonId~0           -> BIND POSE (animation NOT applied) = frozen
 *   maxdev>0.1 + changes climbing -> skeleton IS animating
 *   changes==0                   -> palette static (not re-posed) */
static int mcsm_anim_pose_diag_enabled(void) {
    static int s_enabled = -1;
    if (s_enabled < 0) {
        SceUID fd = sceIoOpen(DATA_PATH "animdiag.txt", SCE_O_RDONLY, 0);
        if (fd >= 0) {
            sceIoClose(fd);
            s_enabled = 1;
            l_info("ANIM-POSE diagnostics enabled by animdiag.txt");
        } else {
            s_enabled = 0;
        }
    }
    return s_enabled;
}

static void mcsm_log_anim_pose(GLint location, GLsizei count, const GLfloat *value) {
    if (!mcsm_anim_pose_diag_enabled()) {
        return;
    }
    if (count < 60 || !value) {
        return;
    }
    static uint32_t s_last_hash = 0;
    static unsigned int s_uploads = 0, s_changes = 0;
    uint32_t h = 2166136261u;
    const unsigned char *p = (const unsigned char *)value;
    size_t n = (size_t)count * 4u * sizeof(float);
    for (size_t i = 0; i < n; ++i) { h ^= p[i]; h *= 16777619u; }
    int changed = (h != s_last_hash);
    s_uploads++;
    if (changed) { s_changes++; s_last_hash = h; }

    const GLsizei tf = count * 4;
    float maxdev = 0.0f; int maxbone = -1; int nonid = 0;
    for (GLsizei f = 0; f < tf; ++f) {
        int within = f % 12;
        float expect = (within == 0 || within == 5 || within == 10) ? 1.0f : 0.0f;
        float d = value[f] - expect; if (d < 0.0f) d = -d;
        if (d > 0.01f) ++nonid;
        if (d > maxdev) { maxdev = d; maxbone = f / 12; }
    }
    if (s_uploads <= 12U || (s_uploads % 60U) == 0U || (changed && s_changes <= 32U)) {
        l_info("ANIM-POSE prog=%u loc=%d count=%d maxdev=%.4f @bone%d nonId=%d/%d uploads=%u changes=%u first=%g,%g,%g,%g",
               g_uniform_current_program, location, count, maxdev, maxbone, nonid, (int)tf,
               s_uploads, s_changes, value[0], value[1], value[2], value[3]);
    }
}

void glUniform4fv_soloader(GLint location, GLsizei count, const GLfloat *value) {
    if (uniform_vector_should_skip("glUniform4fv", location, count, value)) return;
    if (count == 1) { if (sprite_uniform_same(location, 4, value)) return; }
    else sprite_uniforms_begin();
    mcsm_log_anim_pose(location, count, value);

#if MCSM_FAST_FINAL_RUNTIME
    int split = gl_uniform4fv_split_telltale(location, count, value);
    if (!split) {
        glUniform4fv(location, count, value);
    }
#else
    GLenum pre_err = drain_gl_errors_limited();
    int split = gl_uniform4fv_split_telltale(location, count, value);
    if (!split) {
        glUniform4fv(location, count, value);
    }
    GLenum err = glGetError();

    static unsigned s_logged = 0;
    if (err != GL_NO_ERROR || pre_err != GL_NO_ERROR || (count > 1 && !split && s_logged < 16U)) {
        l_info("glUniform4fv program=%u loc=%d count=%d split=%d pre=0x%X err=0x%X",
               g_uniform_current_program,
               location,
               count,
               split,
               (unsigned)pre_err,
               (unsigned)err);
        s_logged++;
    }
#endif
}

void glUniform4i_soloader(GLint location, GLint v0, GLint v1, GLint v2, GLint v3) {
    if (uniform_scalar_should_skip("glUniform4i", location)) return;
    sprite_uniforms_other(location, 1);
    glUniform4i(location, v0, v1, v2, v3);
}

void glUniform4iv_soloader(GLint location, GLsizei count, const GLint *value) {
    if (uniform_vector_should_skip("glUniform4iv", location, count, value)) return;
    sprite_uniforms_other(location, count);
    glUniform4iv(location, count, value);
}

void glUniformMatrix2fv_soloader(GLint location, GLsizei count, GLboolean transpose, const GLfloat *value) {
    if (uniform_vector_should_skip("glUniformMatrix2fv", location, count, value)) return;
    sprite_uniforms_other(location, count);
    glUniformMatrix2fv(location, count, transpose, value);
}

void glUniformMatrix3fv_soloader(GLint location, GLsizei count, GLboolean transpose, const GLfloat *value) {
    if (uniform_vector_should_skip("glUniformMatrix3fv", location, count, value)) return;
    sprite_uniforms_other(location, count);
    glUniformMatrix3fv(location, count, transpose, value);
}

void glUniformMatrix4fv_soloader(GLint location, GLsizei count, GLboolean transpose, const GLfloat *value) {
    if (uniform_vector_should_skip("glUniformMatrix4fv", location, count, value)) return;

    GLint program = 0;
    glGetIntegerv(GL_CURRENT_PROGRAM, &program);
    if (!program)
        program = (GLint)g_uniform_current_program;

    /* Match the upstream PvZ2Native workaround: resolve the single mat4 against
     * the program that is actually bound, not the location cached by the game
     * for a different program. */
    if (program > 0) {
        GLint actual = sole_mat4_location((GLuint)program);
        if (actual >= 0 && actual != location) {
            static unsigned remap_logs = 0;
            if (remap_logs++ < 12U)
                l_warn("[PvZ2 MAT4] program=%d remap location %d -> %d",
                       program, location, actual);
            location = actual;
        }
    }

    /* The screen projection is shared by many zombie/plant sprite batches.
     * Re-uploading identical bytes dirties vitaGL's uniform buffer each time.
     * Cache only the verified sole mat4, normal transpose mode, with the
     * optional direct-GL composite repair disabled. Relink/delete clear state. */
    mat4_program_state *upload_state = program > 0 ? mat4_state_get((GLuint)program) : NULL;
    int cache_upload = upload_state && count == 1 && transpose == GL_FALSE &&
        upload_state->sole_location >= 0 && location == upload_state->sole_location &&
        !comp_fix_enabled();
    if (cache_upload && upload_state->have_upload &&
        memcmp(upload_state->last_upload, value, sizeof(upload_state->last_upload)) == 0) {
        ++pvz2_matrix_uploads_skipped;
        return;
    }
    if (upload_state && !cache_upload) upload_state->have_upload = 0;

    const GLfloat *upload_value = value;
    GLfloat repaired[16];
    if (count == 1 && value && program > 0) {
        mat4_program_state *state = mat4_state_get((GLuint)program);
        int finite = 1;
        for (int i = 0; i < 16; ++i) {
            GLfloat v = value[i];
            if (v != v || v > 3.0e38f || v < -3.0e38f) {
                finite = 0;
                break;
            }
        }

        if (finite) {
            memcpy(state->last_finite, value, sizeof(state->last_finite));
            state->have_last_finite = 1;
        } else {
            static unsigned repair_logs = 0;
            if (repair_logs++ < 12U)
                l_warn("[PvZ2 MAT4] program=%d non-finite matrix; last_finite=%d",
                       program, state->have_last_finite);
            if (!state->have_last_finite)
                return;

            memcpy(repaired, state->last_finite, sizeof(repaired));
            /* Preserve the intended orientation: infinity retains the sign of
             * the divide-by-zero which created it; NaN carries no useful sign. */
            for (int i = 0; i < 16; ++i) {
                GLfloat bad = value[i];
                if (bad != bad || (bad <= 3.0e38f && bad >= -3.0e38f))
                    continue;
                int want_negative = bad < 0.0f;
                if (want_negative != (repaired[i] < 0.0f))
                    repaired[i] = -repaired[i];
            }
            /* Vita3K/Dynarmic can canonicalize the two orientation infinities
             * to NaN, losing the signs that upstream PvZ2Native transfers.
             * The user's visible frame then has the correct geometry but is
             * upside down. For a non-finite 2D screenMatrix the intended
             * Android coordinate system is always Y-down: -Y scale, +Y bias. */
            if (value[5] != value[5] && repaired[5] > 0.0f)
                repaired[5] = -repaired[5];
            if (value[13] != value[13] && repaired[13] < 0.0f)
                repaired[13] = -repaired[13];
            upload_value = repaired;
        }
    }

    /* Remember what is really uploaded so the optional composite diagnostic
     * observes the repaired matrix rather than the rejected Inf/NaN input. */
    if (count == 1 && upload_value && comp_fix_enabled()) {
        if (transpose) {
            for (int r = 0; r < 4; r++) for (int c = 0; c < 4; c++)
                g_last_mat4[c*4 + r] = upload_value[r*4 + c];
        } else {
            for (int i = 0; i < 16; i++) g_last_mat4[i] = upload_value[i];
        }
        g_last_mat4_loc = location;
        g_last_mat4_have = 1;
    }
    sprite_uniforms_other(location, count);
    glUniformMatrix4fv(location, count, transpose, upload_value);
    if (cache_upload) {
        memcpy(upload_state->last_upload, upload_value, sizeof(upload_state->last_upload));
        upload_state->have_upload = 1;
    }
}

void glTexStorage2D_soloader(GLenum target, GLsizei levels, GLenum internalformat,
                             GLsizei width, GLsizei height) {
    if (levels <= 0 || width <= 0 || height <= 0) {
        return;
    }

    if (internalformat == GL_ETC1_RGB8_OES) {
        static int warned = 0;
        if (!warned) {
            l_warn("glTexStorage2D: ETC1 immutable storage is unsupported; relying on runtime fallback.");
            warned = 1;
        }
        return;
    }

    GLenum format = 0;
    GLenum type = GL_UNSIGNED_BYTE;
    if (!resolve_tex_storage_format(internalformat, &format, &type)) {
        static int warned = 0;
        if (!warned) {
            l_warn("glTexStorage2D: unsupported internalformat 0x%X.", internalformat);
            warned = 1;
        }
        return;
    }

    GLsizei w = width;
    GLsizei h = height;
    for (GLsizei level = 0; level < levels; ++level) {
        glTexImage2D_soloader(target, level, format, w, h, 0, format, type, NULL);
        if (w > 1) {
            w >>= 1;
        }
        if (h > 1) {
            h >>= 1;
        }
    }
    /* The engine later uploads to individual levels via glTexSubImage2D.
     * Multi-level textures created this way get the GL default min filter
     * (GL_NEAREST_MIPMAP_LINEAR) but only some levels will actually have
     * data. Without a non-mipmap filter the texture is INCOMPLETE and
     * samples as a flat colour on Vita PVR. Force GL_LINEAR here so the
     * texture renders correctly regardless of which levels get data. */
    force_complete_filter(target);
}

void glInvalidateFramebuffer_soloader(GLenum target, GLsizei numAttachments,
                                      const GLenum *attachments) {
#ifdef USE_PVR_PSP2
    /* PowerVR tile-based GPU MUST discard framebuffer attachments before
     * rendering; stale tile data corrupts frames with random colors/existing
     * framebuffer content. This is the #1 cause of the flashing. */
    glDiscardFramebufferEXT(target, numAttachments, attachments);
#else
    (void)target;
    (void)numAttachments;
    (void)attachments;
#endif
}

GLsync glFenceSync_soloader(GLenum condition, GLbitfield flags) {
    (void)condition;
    (void)flags;
    return (GLsync)&g_sync_sentinel;
}

void glDeleteSync_soloader(GLsync sync) {
    (void)sync;
}

GLenum glClientWaitSync_soloader(GLsync sync, GLbitfield flags, GLuint64 timeout) {
    (void)sync;
    (void)flags;
    (void)timeout;
    return GL_ALREADY_SIGNALED;
}

void glWaitSync_soloader(GLsync sync, GLbitfield flags, GLuint64 timeout) {
    (void)sync;
    (void)flags;
    (void)timeout;
}

// Log what the GPU driver (vitaGL/SceGxm) actually reports, so diagnostics show
// the real hardware identity and not just the PowerVR string we hand to the game.
static void log_real_gl_identity(void) {
    if (g_gl_real_identity_logged) {
        return;
    }
    g_gl_real_identity_logged = 1;

    const GLubyte *real_vendor = glGetString(GL_VENDOR);
    const GLubyte *real_renderer = glGetString(GL_RENDERER);
    const GLubyte *real_version = glGetString(GL_VERSION);
    l_info("GL identity REAL (hardware): vendor=\"%s\" renderer=\"%s\" version=\"%s\"",
           real_vendor ? (const char *)real_vendor : "(null)",
           real_renderer ? (const char *)real_renderer : "(null)",
           real_version ? (const char *)real_version : "(null)");
}

const GLubyte *glGetString_soloader(GLenum name) {
    switch (name) {
        case GL_VENDOR:
            if (!g_gl_identity_logged) {
                l_info("GL identity spoof (to game): vendor=\"%s\" renderer=\"%s\"", k_gl_vendor, k_gl_renderer);
                g_gl_identity_logged = 1;
            }
            log_real_gl_identity();
            return (const GLubyte *)k_gl_vendor;
        case GL_RENDERER:
            if (!g_gl_identity_logged) {
                l_info("GL identity spoof (to game): vendor=\"%s\" renderer=\"%s\"", k_gl_vendor, k_gl_renderer);
                g_gl_identity_logged = 1;
            }
            log_real_gl_identity();
            return (const GLubyte *)k_gl_renderer;
        case GL_VERSION:
            return (const GLubyte *)k_gl_version;
#ifdef GL_SHADING_LANGUAGE_VERSION
        case GL_SHADING_LANGUAGE_VERSION:
            return (const GLubyte *)k_glsl_version;
#endif
        case GL_EXTENSIONS: {
            const GLubyte *extensions = glGetString(name);
            if (extensions && !g_gl_extensions_logged) {
                g_gl_extensions_logged = 1;
                log_relevant_extension_support(get_augmented_extension_string((const char *)extensions));
            }
            return (const GLubyte *)get_augmented_extension_string((const char *)extensions);
        }
        default:
            return glGetString(name);
    }
}

// Replace every occurrence of `find` with `repl` in-place. `repl` MUST be no
// longer than `find` (we only ever shrink), so this is always safe in the
// original buffer. Returns the number of replacements made.
static int glsl_replace_shorter(char *s, const char *find, const char *repl) {
    const size_t flen = strlen(find);
    const size_t rlen = strlen(repl);
    int n = 0;
    char *p = s;
    while ((p = strstr(p, find)) != NULL) {
        memcpy(p, repl, rlen);
        memmove(p + rlen, p + flen, strlen(p + flen) + 1);
        p += rlen;
        n++;
    }
    return n;
}

static int glsl_replace_alloc(char **src_io, size_t *len_io,
                              const char *find, const char *repl) {
    const size_t flen = strlen(find);
    const size_t rlen = strlen(repl);
    const char *src = *src_io;
    const char *scan = src;
    char *dst;
    char *out;
    int n = 0;

    if (!src || flen == 0) {
        return 0;
    }

    while ((scan = strstr(scan, find)) != NULL) {
        n++;
        scan += flen;
    }

    if (n == 0) {
        return 0;
    }

    const size_t old_len = *len_io;
    const size_t new_len = (rlen >= flen)
        ? old_len + ((size_t)n * (rlen - flen))
        : old_len - ((size_t)n * (flen - rlen));
    dst = malloc(new_len + 1);
    if (!dst) {
        l_warn("glShaderSource: allocation failed while rewriting '%s'", find);
        return 0;
    }

    scan = src;
    out = dst;
    while (1) {
        const char *hit = strstr(scan, find);
        size_t prefix_len;
        if (!hit) {
            const size_t tail_len = strlen(scan);
            memcpy(out, scan, tail_len);
            out += tail_len;
            break;
        }
        prefix_len = (size_t)(hit - scan);
        memcpy(out, scan, prefix_len);
        out += prefix_len;
        memcpy(out, repl, rlen);
        out += rlen;
        scan = hit + flen;
    }
    *out = '\0';

    free(*src_io);
    *src_io = dst;
    *len_io = new_len;
    return n;
}

static int glsl_prepend_alloc(char **src_io, size_t *len_io, const char *prefix) {
    if (!src_io || !*src_io || !len_io || !prefix) {
        return 0;
    }

    const size_t prefix_len = strlen(prefix);
    if (prefix_len == 0) {
        return 0;
    }

    const size_t old_len = *len_io;
    char *dst = malloc(prefix_len + old_len + 1);
    if (!dst) {
        l_warn("glShaderSource: allocation failed while prepending shader fixup");
        return 0;
    }

    memcpy(dst, prefix, prefix_len);
    memcpy(dst + prefix_len, *src_io, old_len + 1);
    free(*src_io);
    *src_io = dst;
    *len_io = prefix_len + old_len;
    return 1;
}

static int promote_shader_precision_for_vita(char **src_io, size_t *len_io) {
    int changed = 0;

    // Telltale's PowerVR shaders lean on lowp varyings/default fragment math.
    // On Vita/PVR this compiles cleanly but can quantize or clamp color-heavy
    // paths into flashing flat colors. Keep the rewrite to the common aliases
    // seen in dumped shaders so vertex/fragment varying precision stays paired.
    changed += glsl_replace_alloc(src_io, len_io,
                                  "#define ulow uniform lowp",
                                  "#define ulow uniform mediump");
    changed += glsl_replace_alloc(src_io, len_io,
                                  "#define vlow varying lowp",
                                  "#define vlow varying mediump");
    changed += glsl_replace_alloc(src_io, len_io,
                                  "precision lowp float;",
                                  "precision mediump float;");
    return changed;
}

// vitaGL's ShaccCg translator cannot compile a few PowerVR-specific GLSL
// features the game's shaders use. A shader that fails to compile yields an
// invalid GL program, and the engine then crashes (heap corruption) while
// enumerating that program's uniforms in GFXPlatform::CreateProgram.
//
// Rewrite those constructs into something legal so the shader compiles and the
// program links. Rendering for that material is wrong (framebuffer-fetch blend
// / shadow comparison are neutralized), but boot no longer crashes — this is a
// probe to see whether the title screen renders without the real PowerVR
// driver. All substitutions are <= the original length so they are done in
// place on `src`. Returns non-zero if anything was changed.
/* The neutralizer replaces gl_LastFragData references with vec4(1.0) and
 * comments out unsupported extension pragmas. The shaders use #define macros:
 *   #define ttFragIn0 gl_LastFragData[0]
 * After replacement this becomes:
 *   #define ttFragIn0 vec4(1.0)
 * All ttFragIn0 references in the shader body then resolve to opaque white.
 * vec4(x) fills all 4 components with x in GLSL ES 1.00 per the spec,
 * so mix(vec4(1.0), surf, alpha) = surf*alpha + white*(1-alpha) which
 * equals surf for opaque geometry (α≈1). This is the standard approach used
 * by the soloader-boilerplate reference port for unsupported extensions. */
static int neutralize_unsupported_glsl(char **src_io, size_t *len_io) {
    int changed = 0;
    char *src = src_io ? *src_io : NULL;

    if (!src || !len_io) {
        return 0;
    }

    /* Replace gl_LastFragData with vec4(1.0) = white.
     * In GLSL ES, vec4(x) fills ALL 4 components with x per the spec.
     * mix(white, surf, alpha) = white*(1-α) + surf*α, which equals
     * surf for opaque geometry (α≈1). Replacements use glsl_replace_shorter
     * because vec4(1.0) is shorter than gl_LastFragData[0]. */
    if (strstr(src, "gl_LastFragData")) {
        changed += glsl_replace_shorter(src, "gl_LastFragData[0]", "vec4(1.0)");
        changed += glsl_replace_shorter(src, "gl_LastFragData[1]", "vec4(1.0)");
        changed += glsl_replace_shorter(src, "gl_LastFragData[2]", "vec4(1.0)");
        changed += glsl_replace_shorter(src, "gl_LastFragData[3]", "vec4(1.0)");
        changed += glsl_replace_shorter(src, "gl_LastFragData",    "vec4(1.0)");
    }

    /* Disable fragment-depth writes without leaving unsupported built-ins for
     * ShaccCg. Assignments become writes to an ordinary throwaway float. */
    if (strstr(src, "gl_FragDepth")) {
        changed += glsl_prepend_alloc(src_io, len_io, "float mcsm_unused_frag_depth;\n");
        src = *src_io;
        changed += glsl_replace_alloc(src_io, len_io, "gl_FragDepthEXT", "mcsm_unused_frag_depth");
        src = *src_io;
        changed += glsl_replace_alloc(src_io, len_io, "gl_FragDepth", "mcsm_unused_frag_depth");
        src = *src_io;
    }

    changed += glsl_replace_alloc(src_io, len_io, "sampler2DShadow", "sampler2D");
    src = *src_io;
    changed += glsl_replace_alloc(src_io, len_io, "samplerCubeShadow", "samplerCube");
    src = *src_io;
    changed += glsl_replace_alloc(src_io, len_io, "shadow2DProjEXT", "texture2DProj");
    src = *src_io;
    changed += glsl_replace_alloc(src_io, len_io, "shadow2DProj", "texture2DProj");
    src = *src_io;
    changed += glsl_replace_alloc(src_io, len_io, "shadow2DEXT", "texture2D");
    src = *src_io;
    changed += glsl_replace_alloc(src_io, len_io, "shadow2D", "texture2D");
    src = *src_io;

    changed += glsl_replace_alloc(src_io, len_io, "texture2DProjLodEXT", "texture2DProj");
    src = *src_io;
    changed += glsl_replace_alloc(src_io, len_io, "texture2DProjLod", "texture2DProj");
    src = *src_io;
    changed += glsl_replace_alloc(src_io, len_io, "texture2DLodEXT", "texture2D");
    src = *src_io;
    changed += glsl_replace_alloc(src_io, len_io, "texture2DLod", "texture2D");
    src = *src_io;
    changed += glsl_replace_alloc(src_io, len_io, "textureCubeLodEXT", "textureCube");
    src = *src_io;
    changed += glsl_replace_alloc(src_io, len_io, "textureCubeLod", "textureCube");
    src = *src_io;

    /* Comment out unsupported extension pragmas */
    static const char *exts[] = {
        "#extension GL_EXT_shader_framebuffer_fetch",
        "#extension GL_ARM_shader_framebuffer_fetch",
        "#extension GL_EXT_shadow_samplers",
        "#extension GL_EXT_frag_depth",
        "#extension GL_EXT_shader_texture_lod",
        "#extension GL_ARB_shader_texture_lod",
    };
    for (size_t e = 0; e < sizeof(exts) / sizeof(exts[0]); ++e) {
        char *ext = strstr(src, exts[e]);
        while (ext) {
            ext[0] = '/';
            ext[1] = '/';
            changed++;
            ext = strstr(ext + 2, exts[e]);
        }
    }

    return changed;
}

void glGetShaderiv_soloader(GLuint shader, GLenum pname, GLint *params) {
    /* vitaGL VGL_MODE_POSTPONED defers the real GLSL->GXP compile to
     * glLinkProgram, so glGetShaderiv(GL_COMPILE_STATUS) reports 0 right after
     * glCompileShader. SexyAppFramework checks this, treats the shader as
     * failed, and crashes logging the (empty) info log. Report success here;
     * a genuine translation failure still surfaces truthfully at
     * glGetProgramiv(GL_LINK_STATUS). */
#ifndef USE_PVR_PSP2
    /* Only for vitaGL POSTPONED mode. The native PVR driver compiles
     * immediately, so COMPILE_STATUS is truthful and must NOT be faked. */
    if (pname == GL_COMPILE_STATUS) {
        if (params) *params = GL_TRUE;
        return;
    }
#endif
    glGetShaderiv(shader, pname, params);
}

void glShaderSource_soloader(GLuint shader, GLsizei count,
                             const GLchar **string, const GLint *_length) {
#ifdef DEBUG_OPENGL
    sceClibPrintf("[gl_dbg] glShaderSource<%p>(shader: %i, count: %i, string: %p, length: %p)\n", __builtin_return_address(0), shader, count, string, _length);
#endif
    if (!string) {
        l_error("<%p> Shader source string is NULL, count: %i",
                   __builtin_return_address(0), count);
        skip_next_compile = GL_TRUE;
        return;
    } else if (!*string) {
        l_error("<%p> Shader source *string is NULL, count: %i",
                   __builtin_return_address(0), count);
        skip_next_compile = GL_TRUE;
        return;
    }

    size_t total_length = 0;

    for (int i = 0; i < count; ++i) {
        total_length += get_shader_source_part_length(string[i], _length, i);
    }

    char * str = malloc(total_length+1);
    size_t l = 0;

    for (int i = 0; i < count; ++i) {
        const size_t part_len = get_shader_source_part_length(string[i], _length, i);
        memcpy(str + l, string[i], part_len);
        l += part_len;
    }
    str[total_length] = '\0';

    int precision_promotions = promote_shader_precision_for_vita(&str, &total_length);
    if (precision_promotions) {
        static unsigned s_precision_logged = 0;
        if (s_precision_logged++ < 8U) {
            l_info("glShaderSource(%u): promoted %d lowp shader precision qualifiers to mediump.",
                   shader, precision_promotions);
        }
    }

#ifndef USE_PVR_PSP2
    if (neutralize_unsupported_glsl(&str, &total_length)) {
        static unsigned s_neutralized_logged = 0;
        if (s_neutralized_logged++ < 8U) {
            l_info("glShaderSource(%u): neutralized unsupported GLSL features "
                   "(framebuffer-fetch/shadow/depth/lod) so the shader can compile.", shader);
        }
    }
#endif

#ifndef USE_PVR_PSP2
    shader_pairs_source_changed(shader);
#endif
    track_shader_source(shader, str, total_length);
    load_shader(shader, str, total_length);

    free(str);
}

void glCompileShader_soloader(GLuint shader) {
#ifdef DEBUG_OPENGL
    sceClibPrintf("[gl_dbg] glCompileShader<%p>(shader: %i)\n", __builtin_return_address(0), shader);
#endif

#ifndef USE_GXP_SHADERS
    if (!skip_next_compile) {
        /* Match PvZ2Native's libGLES contract: ShaderSource owns translation;
         * CompileShader is one direct driver call.  Re-uploading the tracked
         * source here was inherited from another port and made VitaGL replace
         * its source buffer at the exact first-compile crash boundary. */
        glCompileShader(shader);
#ifdef DUMP_COMPILED_SHADERS
        void *bin = vglMalloc(32 * 1024);
        GLsizei len;
        vglGetShaderBinary(shader, 32 * 1024, &len, bin);
        file_save(next_shader_fname, bin, len);
        vglFree(bin);
#endif
    }
    skip_next_compile = GL_FALSE;
#endif
}

#ifndef USE_PVR_PSP2
#include "utils/shader_pairs.h"
#endif

void glLinkProgram_soloader(GLuint program) {
    program_caches_invalidate(program);
    if (g_uniform_current_program == program) g_last_mat4_have = 0;
#ifndef USE_PVR_PSP2
    launch_state_mark_gl_phase(2);
#endif
    uint64_t begin = sceKernelGetSystemTimeWide();
#ifndef USE_PVR_PSP2
    shader_pairs_link(program);
#else
    glLinkProgram(program);
#endif
    pvz2_program_link_us += (unsigned)(sceKernelGetSystemTimeWide() - begin);
#ifndef USE_PVR_PSP2
    launch_state_mark_gl_phase(0);
#endif
    log_program_link_failure(program);
}

#if defined(USE_GLSL_SHADERS) && defined(DUMP_COMPILED_SHADERS)
void load_shader(GLuint shader, const char * string, size_t length) {
    char* sha_name = str_sha1sum(string, length);

    char gxp_path[256];
    snprintf(gxp_path, sizeof(gxp_path), DATA_PATH"gxp/%s.gxp", sha_name);

    if (file_exists(gxp_path)) {
        uint8_t *buffer;
        size_t size;

        file_load(gxp_path, &buffer, &size);

        glShaderBinary(1, &shader, 0, buffer, (int32_t) size);

        free(buffer);
        skip_next_compile = GL_TRUE;
    } else {
        glShaderSource(shader, 1, &string, &length);
        strcpy(next_shader_fname, gxp_path);
    }

    free(sha_name);
}
#elif defined(USE_GLSL_SHADERS)
void load_shader(GLuint shader, const char * string, size_t length) {
    (void)length;
    glShaderSource(shader, 1, &string, NULL);
}
#elif defined(USE_CG_SHADERS) && defined(DUMP_COMPILED_SHADERS)
void load_shader(GLuint shader, const char * string, size_t length) {
    char* sha_name = str_sha1sum(string, length);

    char gxp_path[256];
    char cg_path[256];
    snprintf(gxp_path, sizeof(gxp_path), DATA_PATH"gxp/%s.gxp", sha_name);
    snprintf(cg_path, sizeof(cg_path), DATA_PATH"cg/%s.cg", sha_name);

    if (file_exists(gxp_path)) {
        uint8_t *buffer;
        size_t size;

        file_load(gxp_path, &buffer, &size);

        glShaderBinary(1, &shader, 0, buffer, (int32_t) size);

        free(buffer);
        skip_next_compile = GL_TRUE;
    } else if (file_exists(cg_path)) {
        char *buffer;
        size_t size;

        file_load(cg_path, (uint8_t **) &buffer, &size);

        glShaderSource(shader, 1, &string, &size);
        strcpy(next_shader_fname, gxp_path);

        free(buffer);
        skip_next_compile = GL_FALSE;
    } else {
        l_warn("Encountered an untranslated shader %s, saving GLSL "
               "and using a dummy shader.", sha_name);

        char glsl_path[256];
        snprintf(glsl_path, sizeof(glsl_path), DATA_PATH"glsl/%s.glsl", sha_name);
        file_mkpath(glsl_path, 0777);
        file_save(glsl_path, (const uint8_t *) string, length);

        if (strstr(string, "gl_FragColor")) {
            const char *dummy_shader = "float4 main() { return float4(1.0,1.0,1.0,1.0); }";
            int32_t dummy_shader_len = (int32_t) strlen(dummy_shader);
            glShaderSource(shader, 1, &dummy_shader, &dummy_shader_len);
        } else {
            const char *dummy_shader = "void main(float4 out gl_Position : POSITION ) { gl_Position = float4(1.0,1.0,1.0,1.0); }";
            int32_t dummy_shader_len = (int32_t) strlen(dummy_shader);
            glShaderSource(shader, 1, &dummy_shader, &dummy_shader_len);
        }

        skip_next_compile = GL_FALSE;
    }

    free(sha_name);
}
#elif defined(USE_CG_SHADERS) || defined(USE_GXP_SHADERS)
void load_shader(GLuint shader, const char * string, size_t length) {
    char* sha_name = str_sha1sum(string, length);

    char path[256];
#ifdef USE_CG_SHADERS
    snprintf(path, sizeof(path), DATA_PATH"cg/%s.cg", sha_name);
#else
    snprintf(path, sizeof(path), DATA_PATH"gxp/%s.gxp", sha_name);
#endif

    if (file_exists(path)) {
#ifdef USE_CG_SHADERS
        char *buffer;
        size_t size;

        file_load(path, (uint8_t **) &buffer, &size);

        glShaderSource(shader, 1, &string, &size);

        free(buffer);
#else
        uint8_t *buffer;
        size_t size;

        file_load(path, &buffer, &size);

        glShaderBinary(1, &shader, 0, buffer, (int32_t) size);

        free(buffer);
#endif
    } else {
        l_warn("Encountered an untranslated shader %s, saving GLSL "
               "and using a dummy shader.", sha_name);

        char glsl_path[256];
        snprintf(glsl_path, sizeof(glsl_path), DATA_PATH"glsl/%s.glsl", sha_name);
        file_mkpath(glsl_path, 0777);
        file_save(glsl_path, (const uint8_t *) string, length);

        if (strstr(string, "gl_FragColor")) {
            const char *dummy_shader = "float4 main() { return float4(1.0,1.0,1.0,1.0); }";
            int32_t dummy_shader_len = (int32_t) strlen(dummy_shader);
            glShaderSource(shader, 1, &dummy_shader, &dummy_shader_len);
        } else {
            const char *dummy_shader = "void main(float4 out gl_Position : POSITION ) { gl_Position = float4(1.0,1.0,1.0,1.0); }";
            int32_t dummy_shader_len = (int32_t) strlen(dummy_shader);
            glShaderSource(shader, 1, &dummy_shader, &dummy_shader_len);
        }
    }

    free(sha_name);
}
#else
#error "Define one of (USE_GLSL_SHADERS, USE_CG_SHADERS, USE_GXP_SHADERS)"
#endif


/*
 * ====================================================================
 * PVR_PSP2 path: reimplement gl_init / gl_preload / gl_swap
 * ====================================================================
 */
#ifdef USE_PVR_PSP2
#include "utils/pvr_init.h"

void gl_init(void) {
    /*
     * PVR EGL context is set up once during pvr_init_gl,
     * so gl_init is a no-op here.  If the framebuffer size
     * changes between preload and init the caller should
     * call pvr_init_gl directly with the new dimensions.
     */
}

void gl_preload(void) {
    /* no-op: PVR modules are loaded during soloader_init_all */
}

void gl_swap(void) {
    (void)pvr_swap_buffers();
    /* DIAG: per-frame draw activity + free memory. Tells a FROZEN loading screen
     * (static draws/frame) from a screen TRANSITION (draws/frame jumps), and shows
     * if VRAM is exhausted (texture OOM -> black placeholders). */
    {
        static unsigned int s_frame = 0;
        if ((++s_frame % 60u) == 0u) {
            SceKernelFreeMemorySizeInfo mi; mi.size = sizeof(mi);
            unsigned cdram = 0, user = 0;
            if (sceKernelGetFreeMemorySize(&mi) == 0) {
                cdram = (unsigned)(mi.size_cdram / 1024); user = (unsigned)(mi.size_user / 1024);
            }
            l_warn("FRAMEDRAW frame=%u draws/frame=%u verts=%lu free_user=%uKB free_cdram=%uKB",
                   s_frame, g_frame_draw_calls, g_frame_draw_verts, user, cdram);
        }
        g_frame_draw_calls = 0;
        g_frame_draw_verts = 0;
    }
}

/* Passthrough stubs needed by dynlib.c; in PVR mode the game renders directly
 * to the display FBO 0 so these are identity operations. */
static GLuint g_pvr_cur_fbo = 0;
void glBindFramebuffer_soloader(GLenum target, GLuint framebuffer) {
    /* ★ PVR TILE-RESOLVE FIX (2026-07-06): PowerVR SGX is tile-based DEFERRED. When the
     * game renders its scene into an offscreen FBO (70001) and then samples that FBO's
     * color texture to composite it to the display, the tile render must be RESOLVED to
     * memory first — otherwise the sample reads empty tiles = BLACK (the "PVR shows no
     * textures, vitaGL fixed it" MCSM symptom; vitaGL inserts this resolve, raw PVR does
     * not). Force a finish when leaving a non-zero FBO so its texture is valid to sample. */
    if ((target == 0x8D40 /*GL_FRAMEBUFFER*/ || target == 0x8CA9 /*DRAW_FRAMEBUFFER*/) &&
        g_pvr_cur_fbo != 0 && (GLuint)framebuffer != g_pvr_cur_fbo) {
        glFinish();
    }
    if (target == 0x8D40 || target == 0x8CA9) g_pvr_cur_fbo = (GLuint)framebuffer;
    glBindFramebuffer(target, framebuffer);
}
void glViewport_soloader(GLint x, GLint y, GLsizei width, GLsizei height) {
    { static int n = 0; if (n++ < 24) l_warn("[VP] glViewport(%d,%d,%d,%d)", x, y, width, height); }
    glViewport(x, y, width, height);
}
void glScissor_soloader(GLint x, GLint y, GLsizei width, GLsizei height) {
    { static int n = 0; if (n++ < 24) l_warn("[SC] glScissor(%d,%d,%d,%d)", x, y, width, height); }
    glScissor(x, y, width, height);
}
/* Passthrough — the game's real clear color is honored. (Log it once so we know what
 * the loading screen clears to; a black clear + no visible draws = genuinely black.) */
void glClearColor_soloader(GLfloat r, GLfloat g, GLfloat b, GLfloat a) {
    { static int n = 0; if (n++ < 8) l_warn("[CLR] glClearColor(%.2f,%.2f,%.2f,%.2f)", r, g, b, a); }
    glClearColor(r, g, b, a);
}
#endif /* USE_PVR_PSP2 */

void glDrawArrays_soloader(GLenum mode, GLint first, GLsizei count) {
    if (!pvz2_profile_sample) { glDrawArrays_soloader_impl(mode, first, count); return; }
    unsigned start = (unsigned)sceKernelGetSystemTimeWide();
    glDrawArrays_soloader_impl(mode, first, count);
    pvz2_profile_draw_us += (unsigned)sceKernelGetSystemTimeWide() - start;
}

void glDrawElements_soloader(GLenum mode, GLsizei count, GLenum type, const void *indices) {
    if (!pvz2_profile_sample) { glDrawElements_soloader_impl(mode, count, type, indices); return; }
    unsigned start = (unsigned)sceKernelGetSystemTimeWide();
    glDrawElements_soloader_impl(mode, count, type, indices);
    pvz2_profile_draw_us += (unsigned)sceKernelGetSystemTimeWide() - start;
}

void glTexImage2D_pvz2(GLenum target, GLint level, GLint internalformat, GLsizei width, GLsizei height, GLint border, GLenum format, GLenum type, const void *pixels) {
    if (!pvz2_logging_enabled) {
        glTexImage2D_pvz2_impl(target, level, internalformat, width, height, border, format, type, pixels);
        return;
    }
    unsigned start = (unsigned)sceKernelGetSystemTimeWide();
    glTexImage2D_pvz2_impl(target, level, internalformat, width, height, border, format, type, pixels);
    pvz2_profile_upload_us += (unsigned)sceKernelGetSystemTimeWide() - start;
    ++pvz2_profile_uploads;
}
