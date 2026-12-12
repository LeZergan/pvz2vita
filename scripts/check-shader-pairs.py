"""Exercise production pair-cache ownership, key boundaries and failure paths,
including the persistent cache across simulated relaunches."""
from pathlib import Path
import subprocess, tempfile, shutil
r = Path(__file__).resolve().parents[1]
w = Path(tempfile.mkdtemp(prefix='shader-pairs-', dir=r/'out'))
c = r'''
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
typedef unsigned GLuint, GLenum;
typedef int GLint, GLsizei;
#define GL_FALSE 0
#define GL_LINK_STATUS 1
#define GL_SHADER_TYPE 2
#define GL_VERTEX_SHADER 3
#define GL_FRAGMENT_SHADER 4
#define PVZ2_VGL_PROGRAM_LIMIT 1024u
typedef struct { char *owned_source; size_t owned_source_len; } shader_diag_entry;
static shader_diag_entry diag[2048];
static struct { unsigned live, refs, dirty, compiled, type, binary_len; unsigned char binary[96]; } sh[2048];
static struct { unsigned live, linked, shaders[2], attribute; } pr[1025];
static unsigned compiles, links, fail_alloc, fail_program, fail_link, oversized, writes, fail_create;
static unsigned pvz2_pair_hits, pvz2_pair_misses, pvz2_pair_bypasses;
static void *test_malloc(size_t n) { return fail_alloc ? NULL : malloc(n); }
#define malloc test_malloc
static shader_diag_entry *get_shader_diag_entry(GLuint s, int create) {
    assert(!create); return diag[s].owned_source ? &diag[s] : NULL;
}
static GLuint glCreateProgram(void) {
    if(fail_program) return fail_program;
    for(unsigned p=1;p<=1024;++p) if(!pr[p].live) { memset(&pr[p],0,sizeof(pr[p])); pr[p].live=1; return p; }
    return 0;
}
static int glIsProgram(GLuint p) { assert(p && p<=1024); return pr[p].live; }
static void glGetAttachedShaders(GLuint p,GLsizei n,GLsizei *count,GLuint *out) {
    assert(n==2); *count=0;
    for(unsigned i=0;i<2;++i) if(pr[p].shaders[i]) out[(*count)++]=pr[p].shaders[i];
}
static void glGetShaderiv(GLuint s,GLenum name,GLint *out) { assert(name==GL_SHADER_TYPE);*out=sh[s].type; }
static void glGetProgramiv(GLuint p,GLenum name,GLint *out) {
    *out=name==GL_LINK_STATUS ? pr[p].linked : oversized ? 2*1024*1024 : 1000;
}
static void unref(GLuint s) { assert(sh[s].refs); if(!--sh[s].refs && sh[s].dirty) sh[s].live=0; }
static void glAttachShader(GLuint p,GLuint s) {
    assert(pr[p].live && !pr[p].linked && sh[s].live);
    unsigned i=sh[s].type==GL_VERTEX_SHADER ? 0:1;
    ++sh[s].refs; if(pr[p].shaders[i]) unref(pr[p].shaders[i]); pr[p].shaders[i]=s;
}
static void glLinkProgram(GLuint p) {
    ++links; if(fail_link || pr[p].linked) return;
    for(unsigned i=0;i<2;++i) { unsigned s=pr[p].shaders[i]; if(s && !sh[s].compiled) { ++compiles; sh[s].compiled=1; } }
    pr[p].linked=1;
}
static GLuint glCreateShader(GLenum type) {
    if(fail_create) return 0;
    for(unsigned s=1;s<2048;++s) if(!sh[s].live) { memset(&sh[s],0,sizeof(sh[s]));sh[s].live=1;sh[s].type=type;return s; }
    return 0;
}
static void glDeleteShader(GLuint s) { assert(sh[s].live); if(sh[s].refs) sh[s].dirty=1; else sh[s].live=0; }
/* Serialized form: stage tag, length, then the source the shader compiled. */
static void vglGetShaderBinary(GLuint s,GLsizei cap,GLsizei *len,void *out) {
    assert(sh[s].live && sh[s].compiled && diag[s].owned_source);
    unsigned char *b=out; size_t n=2+diag[s].owned_source_len; assert((GLsizei)n<=cap);
    b[0]=sh[s].type==GL_VERTEX_SHADER?'V':'F'; b[1]=(unsigned char)n;
    memcpy(b+2,diag[s].owned_source,n-2); *len=(GLsizei)n;
}
static void glShaderBinary(GLsizei count,const GLuint *h,GLenum format,const void *blob,GLsizei len) {
    assert(count==1 && !format && sh[*h].live && !sh[*h].compiled && len<=96);
    memcpy(sh[*h].binary,blob,(size_t)len); sh[*h].binary_len=(unsigned)len; sh[*h].compiled=1;
}
static int blob_ok(const void *blob,size_t len,int fragment) {
    const unsigned char *b=blob; return len>=2 && b[0]==(fragment?'F':'V') && b[1]==(unsigned char)len;
}
#include "utils/shader_pairs.h"
static GLuint shader(unsigned type,const char *source) {
    for(unsigned s=1;s<2048;++s) if(!sh[s].live) {
        memset(&sh[s],0,sizeof(sh[s]));sh[s].live=1;sh[s].type=type;
        free(diag[s].owned_source);
        diag[s]=(shader_diag_entry){source ? strdup(source) : NULL, source ? strlen(source):0};return s;
    } abort();
}
static GLuint pair(const char *v,const char *f) {
    GLuint p=glCreateProgram();
    glAttachShader(p,shader(GL_VERTEX_SHADER,v));glAttachShader(p,shader(GL_FRAGMENT_SHADER,f));return p;
}
static void cleanup(GLuint p) {
    for(unsigned i=0;i<2;++i) { unsigned s=pr[p].shaders[i];sh[s].dirty=1;unref(s); }
    pr[p].live=0;
}
static void reset(void) {
    for(unsigned i=0;i<shader_pair_count;++i) free(shader_pairs[i].source);
    memset(shader_pairs,0,sizeof(shader_pairs));memset(pr,0,sizeof(pr));memset(sh,0,sizeof(sh));
    shader_pair_count=shader_pair_source_bytes=shader_pair_binary_bytes=0;
    fail_alloc=fail_program=fail_link=oversized=0;
    pvz2_pair_hits=pvz2_pair_misses=pvz2_pair_bypasses=compiles=links=0;
    fail_create=0;
}
static int binary_is(unsigned s,char tag,const char *source) {
    return sh[s].binary_len==2+strlen(source) && sh[s].binary[0]==tag && !memcmp(sh[s].binary+2,source,strlen(source));
}
static void persistent_cache(const char *root) {
    Pvz2ShaderCacheStats st;
    reset(); pvz2_shader_cache_configure(root,0x1234,blob_ok); pvz2_shader_cache_take_stats(&st);
    /* Launch 1: compile, then persist the pair. */
    GLuint p=pair("vertex-a","fragment-a"); shader_pairs_link(p);
    assert(compiles==2 && pr[p].linked && shader_pair_count==1);
    pvz2_shader_cache_take_stats(&st); assert(st.stored==1 && st.misses==1 && !st.hits);
    cleanup(p);
    /* Launch 2: no compilation; fresh shaders carry the stored binaries. The
     * handles they get still carry stale tracked sources. */
    reset(); for(unsigned i=3;i<5;++i) { free(diag[i].owned_source); diag[i]=(shader_diag_entry){strdup("stale"),5}; }
    p=pair("vertex-a","fragment-a"); unsigned gv=pr[p].shaders[0],gf=pr[p].shaders[1];
    pr[p].attribute=7; shader_pairs_link(p);
    assert(compiles==0 && pr[p].linked && pr[p].attribute==7 && links==1);
    unsigned v=pr[p].shaders[0],f=pr[p].shaders[1];
    assert(v!=gv && f!=gf && sh[gv].refs==0 && sh[gf].refs==0);
    assert(binary_is(v,'V',"vertex-a") && binary_is(f,'F',"fragment-a"));
    assert(!diag[v].owned_source && !diag[f].owned_source);
    assert(sh[v].dirty && sh[f].dirty && sh[v].refs==2 && sh[f].refs==2 && shader_pair_count==1);
    pvz2_shader_cache_take_stats(&st); assert(st.hits==1 && !st.stored && !st.misses);
    /* Same session: the retained pair serves it without another disk read. */
    cleanup(p); sh[gv].live=sh[gf].live=0;
    assert(sh[v].live && sh[v].refs==1);
    p=pair("vertex-a","fragment-a"); shader_pairs_link(p);
    assert(pvz2_pair_hits==1 && compiles==0 && pr[p].shaders[0]==v);
    pvz2_shader_cache_take_stats(&st); assert(!st.hits && !st.misses);
    cleanup(p);
    /* Disk hit with retention full: the program owns the only reference. */
    reset(); shader_pair_count=SHADER_PAIR_CAP;
    p=pair("vertex-a","fragment-a"); shader_pairs_link(p);
    v=pr[p].shaders[0]; f=pr[p].shaders[1];
    assert(compiles==0 && sh[v].refs==1 && sh[v].dirty);
    cleanup(p); assert(!sh[v].live && !sh[f].live);
    shader_pair_count=0; pvz2_shader_cache_take_stats(&st); assert(st.hits==1);
    /* A pair differing in either stage compiles and is stored separately. */
    reset(); p=pair("vertex-a","fragment-b"); shader_pairs_link(p);
    assert(compiles==2); cleanup(p);
    reset(); p=pair("vertex-b","fragment-a"); shader_pairs_link(p);
    assert(compiles==2); cleanup(p);
    pvz2_shader_cache_take_stats(&st); assert(st.stored==2 && st.misses==2 && !st.hits);
    /* No shader handles: fall back to compiling the game's shaders. */
    reset(); fail_create=1; p=pair("vertex-a","fragment-a"); shader_pairs_link(p);
    assert(compiles==2 && pr[p].linked); cleanup(p); pvz2_shader_cache_take_stats(&st);
    /* A failed link stores nothing. */
    reset(); fail_link=1; p=pair("vertex-c","fragment-c"); shader_pairs_link(p);
    pvz2_shader_cache_take_stats(&st); assert(!st.stored); cleanup(p);
    /* Another build key never loads these binaries. */
    reset(); pvz2_shader_cache_configure(root,0x9999,blob_ok);
    p=pair("vertex-a","fragment-a"); shader_pairs_link(p); assert(compiles==2); cleanup(p);
    pvz2_shader_cache_disable(); reset();
}
int main(int argc, char **argv) {
    assert(argc==2); persistent_cache(argv[1]);
    GLuint p=pair("ab","c");pr[p].attribute=5;shader_pairs_link(p);
    assert(compiles==2 && shader_pair_count==1);
    unsigned oldv=pr[p].shaders[0],oldf=pr[p].shaders[1];cleanup(p);
    assert(sh[oldv].live && sh[oldf].live && sh[oldv].refs==1);
    p=pair("ab","c"); unsigned unused=pr[p].shaders[0];sh[unused].dirty=1;pr[p].attribute=9;
    shader_pairs_link(p);assert(compiles==2 && pvz2_pair_hits==1 && pr[p].attribute==9 && !sh[unused].live);
    assert(pr[p].shaders[0]==oldv && sh[oldv].refs==2);
    shader_pairs_link(p);assert(pvz2_pair_hits==1);cleanup(p);
    p=pair("a","bc");shader_pairs_link(p);assert(compiles==4 && pvz2_pair_hits==1);cleanup(p);
    p=pair("ab","different");shader_pairs_link(p);assert(compiles==6);cleanup(p);
    shader_pairs_source_changed(oldv);
    p=pair("ab","c");shader_pairs_link(p);assert(compiles==8 && pvz2_pair_hits==1);cleanup(p);
    p=pair(NULL,"c");shader_pairs_link(p);assert(pvz2_pair_bypasses==1);cleanup(p);
    reset();
    char names[32][16];
    for(unsigned i=0;i<32;++i) { snprintf(names[i],16,"vertex%u",i);p=pair(names[i],"frag");shader_pairs_link(p);cleanup(p); }
    assert(shader_pair_count==16 && compiles==64);
    p=pair(names[0],"frag");shader_pairs_link(p);assert(compiles==64 && pvz2_pair_hits==1);cleanup(p);
    for(unsigned failure=0;failure<5;++failure) {
        reset();p=pair("v","f");
        if(failure==0)fail_alloc=1;if(failure==1)fail_program=~0u;
        if(failure==2)fail_link=1;if(failure==3)oversized=1;
        if(failure==4)shader_pair_source_bytes=SHADER_PAIR_SOURCE_BUDGET;
        shader_pairs_link(p);assert(!shader_pair_count && !pvz2_pair_hits);
        assert(pr[p].linked == (failure!=2));cleanup(p);
    }
    reset();
    puts("PASS: exact pair/stage boundaries, reuse without compilation, per-program attributes, deleted-shader retention, ID reuse, source mutation, capacity, OOM and failed-link fallback; persistent pairs load without compiling across relaunches and release with their program");
}
'''
(w/'check.c').write_text(c)
subprocess.run(['gcc','-O2','-static','-I'+str(r/'vita/direct/source'),str(w/'check.c'),
                str(r/'vita/direct/source/utils/shader_cache.c'),'-o',str(w/'check.exe')],check=True)
run=subprocess.run([str(w/'check.exe'),str(w/'cache')],check=True,capture_output=True,text=True,timeout=5)
(w/'result.txt').write_text(run.stdout)
print(run.stdout.strip()); print(w)
