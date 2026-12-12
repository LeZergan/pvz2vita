"""Run the production RSB block cache against a synthetic archive on the host.

Checks extraction output, which bytes a warm launch reads back (from
/proc/self/io), stale/truncated/corrupt cache repair and the upgrade of
caches written before extraction synced its output. No Vita I/O timing.
"""
from pathlib import Path
import os, random, shutil, subprocess, tempfile, zlib

root = Path(__file__).resolve().parents[1]
src = root / 'vita/direct/source'
miniz = root / 'vita/direct/third_party/miniz'
work = Path(tempfile.mkdtemp(prefix='rsb-cache-', dir=root / 'out'))
for name, body in {
    'psp2/io/stat.h': '#include <sys/stat.h>\n#define sceIoMkdir(p, m) mkdir((p), (m))\n',
    'psp2/kernel/processmgr.h': '#include <stdint.h>\nuint64_t sceKernelGetSystemTimeWide(void);\n',
}.items():
    (work / name).parent.mkdir(parents=True, exist_ok=True)
    (work / name).write_text(body, encoding='utf-8')

# A 2 MiB block that compresses well, behind 4 KiB of unrelated archive bytes.
rng = random.Random(7)
words = [bytes(rng.randrange(256) for _ in range(24)) for _ in range(64)]   # ~10:1, like RSB blocks
raw = b''.join(rng.choice(words) for _ in range(2 * 1024 * 1024 // 24 + 1))[:2 * 1024 * 1024]
packed = zlib.compress(raw, 9)
packed += bytes(-len(packed) % 4096)   # archive alignment padding
archive = bytes(range(256)) * 16 + packed
(work / 'archive.bin').write_bytes(archive)
(work / 'expected.bin').write_bytes(raw)

code = r'''
#include <cassert>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <pthread.h>
#include <string>
#include <vector>
#define DATA_PATH "./"
#define PVZ2_INDEX_PATH "index.idx"
#define MINIZ_NO_ARCHIVE_APIS
#define MINIZ_NO_STDIO
static const char *archive = "archive.bin";
static unsigned upgrades;
extern "C" void telemetry_log(const char *, const char *, ...) {}
extern "C" void _log_print(int, const char *, ...) {}
extern "C" const char *pvz2_obb_path(void) { return archive; }
uint64_t sceKernelGetSystemTimeWide(void) { return 0; }
#include "reimpl/rsb_index_vita.cpp"
extern "C" int pthread_create_soloader(pthread_t *t, const pthread_attr_t_bionic *, void *(*fn)(void *), void *p) {
    return pthread_create(t, nullptr, fn, p);
}
static unsigned long long bytes_read() {   /* read(2) bytes, page cache included */
    FILE *f = fopen("/proc/self/io", "r"); assert(f);
    char line[128]; unsigned long long v = 0;
    while (fgets(line, sizeof line, f)) if (sscanf(line, "rchar: %llu", &v) == 1) break;
    fclose(f); return v;
}
static std::vector<unsigned char> slurp(const char *path) {
    std::vector<unsigned char> b; FILE *f = fopen(path, "rb"); if (!f) return b;
    int c; while ((c = fgetc(f)) != EOF) b.push_back((unsigned char)c);
    fclose(f); return b;
}
static void spit(const char *path, const std::vector<unsigned char> &b) {
    FILE *f = fopen(path, "wb"); assert(f); assert(fwrite(b.data(), 1, b.size(), f) == b.size()); fclose(f);
}
static uint32_t meta_version(const char *path) {
    std::vector<unsigned char> m = slurp((std::string(path) + ".meta").c_str());
    if (m.size() != 24) return 0;
    uint32_t v; memcpy(&v, &m[4], 4); return v;
}
static Entry entry_template;
static Entry fresh() { g_block_cache.clear(); return entry_template; }
static const char *cached() { static char p[256]; snprintf(p, sizeof p, DATA_PATH "cache/rsb452/%08x.bin", entry_template.block_offset); return p; }

int main(int argc, char **argv) {
    assert(argc == 3);
    entry_template.block_offset = 4096;
    entry_template.block_size = (uint32_t)atoi(argv[1]);
    entry_template.unpacked_size = (uint32_t)atoi(argv[2]);
    entry_template.size = entry_template.unpacked_size;
    const std::vector<unsigned char> expected = slurp("expected.bin");
    const uint32_t block = entry_template.block_size, unpacked = entry_template.unpacked_size;

    Entry e = fresh();
    assert(cache_block(e) && e.cache_path == cached());
    assert(slurp(cached()) == expected && meta_version(cached()) == 2);
    puts("PASS: extraction writes the exact unpacked block and a synced (version 2) meta");

    /* Warm launch: the compressed source is checked, the output is not re-read. */
    e = fresh();
    unsigned long long before = bytes_read();
    assert(cache_block(e) && e.cache_path == cached());
    unsigned long long warm = bytes_read() - before;
    assert(warm >= block && warm < block + 64 * 1024 && warm < unpacked / 8);
    printf("PASS: warm reuse read %llu bytes (compressed block %u), not the %u-byte output\n", warm, block, unpacked);

    /* A cache from before synced extraction is read back once, then upgraded. */
    std::vector<unsigned char> meta = slurp((std::string(cached()) + ".meta").c_str());
    meta[4] = 1; spit((std::string(cached()) + ".meta").c_str(), meta);
    e = fresh(); before = bytes_read();
    assert(cache_block(e) && bytes_read() - before >= (unsigned long long)block + unpacked);
    assert(meta_version(cached()) == 2 && slurp(cached()) == expected);
    e = fresh(); before = bytes_read();
    assert(cache_block(e) && bytes_read() - before < block + 64 * 1024);
    puts("PASS: an unsynced (version 1) cache gets one full read-back, then reuses like a synced one");

    /* Version 1 with a flipped output byte is rebuilt. */
    meta[4] = 1; spit((std::string(cached()) + ".meta").c_str(), meta);
    std::vector<unsigned char> bad = expected; bad[1234] ^= 0x40; spit(cached(), bad);
    e = fresh(); assert(cache_block(e) && slurp(cached()) == expected && meta_version(cached()) == 2);
    /* A truncated output is rebuilt even with a synced meta. */
    bad.assign(expected.begin(), expected.begin() + 1000); spit(cached(), bad);
    e = fresh(); assert(cache_block(e) && slurp(cached()) == expected);
    /* Missing meta: rebuilt. */
    remove((std::string(cached()) + ".meta").c_str());
    e = fresh(); assert(cache_block(e) && slurp(cached()) == expected && meta_version(cached()) == 2);
    puts("PASS: corrupt unsynced, truncated and meta-less caches are rebuilt byte-exact");

    /* A changed archive block is never served from the old cache. */
    std::vector<unsigned char> arc = slurp("archive.bin"), alt = arc;
    alt[4096 + block - 1] ^= 1;   /* padding byte: same output, different source */
    spit("other.bin", alt); archive = "other.bin";
    e = fresh(); before = bytes_read();
    assert(cache_block(e) && slurp(cached()) == expected && meta_version(cached()) == 2);
    assert(bytes_read() - before >= (unsigned long long)block * 2);   /* checked, then re-extracted */
    /* A failed extraction leaves no meta that could vouch for old data. */
    alt.assign(arc.begin(), arc.begin() + 4096 + block / 2); spit("short.bin", alt); archive = "short.bin";
    e = fresh(); assert(!cache_block(e));
    assert(slurp((std::string(cached()) + ".meta").c_str()).empty());
    archive = "archive.bin";
    e = fresh(); assert(cache_block(e) && slurp(cached()) == expected && meta_version(cached()) == 2);
    puts("PASS: a changed archive forces re-extraction; a failed extraction drops the old meta");
}
'''
(work / 'check.cpp').write_text(code, encoding='utf-8')
exe = work / 'check.exe'
subprocess.run(['g++', '-O2', '-std=c++17', '-static', '-pthread', '-w', '-I', str(work), '-I', str(src),
                str(work / 'check.cpp'), str(miniz / 'miniz.c'), str(miniz / 'miniz_tinfl.c'),
                str(miniz / 'miniz_tdef.c'), '-o', str(exe)], check=True, timeout=120)
run = subprocess.run([str(exe), str(len(packed)), str(len(raw))], cwd=work, capture_output=True, text=True, timeout=60)
print(run.stdout.strip())
if run.returncode:
    print(run.stderr)
    run.check_returncode()
shutil.rmtree(work / 'cache', ignore_errors=True)
print(work)
