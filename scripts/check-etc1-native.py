#!/usr/bin/env python3
"""Native ETC1 sub-image writes must land exactly where vitaGL's own upload
(SwizzleTexDataETC1, scalar path transcribed below) puts each block."""
from pathlib import Path
import subprocess, tempfile
r = Path(__file__).resolve().parents[1]
with tempfile.TemporaryDirectory() as tmp:
    w = Path(tmp)
    (w/'check.c').write_text(r'''
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "utils/etc1_native.h"

/* vitaGL source/utils/texture_swizzler.cpp: Part1By1, CopyETCBlock and
 * SwizzleTexData1x1<8, CopyETCBlock>; gpu_utils.c ETC1 call arguments. */
static uint32_t Part1By1(uint32_t x) {
    x &= 0x0000ffff; x = (x ^ (x << 8)) & 0x00ff00ff; x = (x ^ (x << 4)) & 0x0f0f0f0f;
    x = (x ^ (x << 2)) & 0x33333333; x = (x ^ (x << 1)) & 0x55555555; return x;
}
static void CopyETCBlock(uint8_t *dst, uint8_t *src) {
    uint32_t a, b; memcpy(&a, src, 4); memcpy(&b, src + 4, 4);
    a = __builtin_bswap32(a); b = __builtin_bswap32(b);
    memcpy(dst, &a, 4); memcpy(dst + 4, &b, 4);
}
static void SwizzleTexData1x1(uint8_t *dst, uint8_t *src, uint32_t x, uint32_t y, uint32_t width,
                              uint32_t height, uint32_t stride, uint32_t tileSize) {
    const uint32_t pixelSize = 8;
    const uint32_t xTwiddleMask = 0xAAAAAAAA | ~((tileSize * tileSize) - 1), yTwiddleMask = 0x55555555 | ~((tileSize * tileSize) - 1);
    const uint32_t xTwiddleOrigin = Part1By1(x) << 1, yTwiddleOrigin = Part1By1(y);
    uint32_t xTwiddle = xTwiddleOrigin, yTwiddle = yTwiddleOrigin;
    for (uint32_t yPos = 0; yPos < height; yPos++) {
        uint8_t *rowAddr = src + (yPos * stride * pixelSize);
        for (uint32_t xPos = 0; xPos < width; xPos++) {
            CopyETCBlock(dst + (xTwiddle + yTwiddle) * pixelSize, rowAddr + (xPos * pixelSize));
            xTwiddle = (xTwiddle - xTwiddleMask) & xTwiddleMask;
        }
        xTwiddle = xTwiddleOrigin;
        yTwiddle = (yTwiddle - yTwiddleMask) & yTwiddleMask;
    }
}
#define ALIGNBLOCK(x, a) (((x) + ((a)-1)) / a)
static uint32_t nearest_po2(uint32_t v) { return pvz2_etc1_po2(v); }
static void vitagl_upload(uint8_t *mip_data, uint8_t *data, uint32_t w, uint32_t h) {
    const uint32_t aligned_width = nearest_po2(w), aligned_height = nearest_po2(h);
    SwizzleTexData1x1(mip_data, data, 0, 0, ALIGNBLOCK(w, 4), ALIGNBLOCK(h, 4), ALIGNBLOCK(w, 4),
                      ALIGNBLOCK(aligned_width < aligned_height ? aligned_width : aligned_height, 4));
}

static unsigned state = 0x2468ace;
static unsigned rnd(void) { state ^= state << 13; state ^= state >> 17; state ^= state << 5; return state; }

int main(void) {
    const uint32_t sizes[] = {4, 8, 12, 16, 20, 32, 60, 64, 100, 128, 256, 300, 512, 1000, 1024, 2048};
    const unsigned n = sizeof(sizes) / sizeof(sizes[0]);
    unsigned textures = 0, writes = 0;
    for (unsigned i = 0; i < n; ++i) for (unsigned j = 0; j < n; ++j) {
        const uint32_t w = sizes[i], h = sizes[j];
        const uint32_t bw = ALIGNBLOCK(w, 4), bh = ALIGNBLOCK(h, 4);
        const size_t storage = (size_t)ALIGNBLOCK(nearest_po2(w), 4) * ALIGNBLOCK(nearest_po2(h), 4) * 8;
        uint8_t *image = malloc((size_t)bw * bh * 8), *want = calloc(1, storage), *got = calloc(1, storage);
        uint8_t *part = malloc((size_t)bw * bh * 8);
        assert(image && want && got && part);
        for (size_t k = 0; k < (size_t)bw * bh * 8; ++k) image[k] = (uint8_t)rnd();
        vitagl_upload(want, image, w, h);
        /* Fill the same image through a random grid of block-aligned
         * sub-rectangles (every block written exactly once, any order). */
        uint32_t y = 0;
        while (y < bh) {
            uint32_t ch = 1 + rnd() % (bh - y < 37 ? bh - y : 37), x = 0;
            while (x < bw) {
                uint32_t cw = 1 + rnd() % (bw - x < 41 ? bw - x : 41);
                for (uint32_t yy = 0; yy < ch; ++yy)
                    memcpy(part + (size_t)yy * cw * 8, image + ((size_t)(y + yy) * bw + x) * 8, (size_t)cw * 8);
                pvz2_etc1_write_blocks(got, w, h, x, y, cw, ch, part);
                ++writes;
                x += cw;
            }
            y += ch;
        }
        assert(!memcmp(want, got, storage));
        memset(got, 0, storage);
        pvz2_etc1_write_blocks(got, w, h, 0, 0, bw, bh, image);
        assert(!memcmp(want, got, storage));
        free(image); free(want); free(got); free(part);
        ++textures;
    }
    printf("PASS: %u texture shapes (square, wide, tall, NPOT), %u sub-image writes byte-identical to vitaGL's ETC1 upload layout\n", textures, writes);
    return 0;
}
''')
    subprocess.run(['gcc', '-O2', '-Wall', '-Wextra', '-Werror', '-fsanitize=address,undefined',
                    '-I' + str(r/'vita/direct/source'), str(w/'check.c'), '-o', str(w/'check.exe')], check=True)
    subprocess.run([str(w/'check.exe')], check=True, timeout=300)
