#ifndef PVZ2_ETC1_NATIVE_H
#define PVZ2_ETC1_NATIVE_H
/* Block layout of a native (GXM) ETC1 texture as vitaGL uploads it, so the
 * loader can update part of one: vitaGL has no glCompressedTexSubImage2D.
 *
 * vitaGL's SwizzleTexDataETC1 treats each 8-byte 4x4 block as one element:
 * both 32-bit halves are byte-swapped, and blocks are stored in Morton order
 * (y in bit 0) inside square tiles whose side is the smaller power-of-two
 * dimension in blocks; tiles follow each other along the longer axis.
 * scripts/check-etc1-native.py compares this with vitaGL's scalar swizzler. */
#include <stdint.h>

static inline uint32_t pvz2_etc1_po2(uint32_t v) {
    v--;
    v |= v >> 1; v |= v >> 2; v |= v >> 4; v |= v >> 8; v |= v >> 16;
    return v + 1;
}

static inline uint32_t pvz2_etc1_spread(uint32_t x) {
    x &= 0x0000ffffu;
    x = (x ^ (x << 8)) & 0x00ff00ffu;
    x = (x ^ (x << 4)) & 0x0f0f0f0fu;
    x = (x ^ (x << 2)) & 0x33333333u;
    x = (x ^ (x << 1)) & 0x55555555u;
    return x;
}

/* Side of the square Morton tile, in blocks, for a width x height texture. */
static inline uint32_t pvz2_etc1_tile_blocks(uint32_t width, uint32_t height) {
    uint32_t w = pvz2_etc1_po2(width), h = pvz2_etc1_po2(height);
    return ((w < h ? w : h) + 3u) / 4u;
}

/* Byte offset of block (bx, by) in the texture's storage. */
static inline uint32_t pvz2_etc1_block_offset(uint32_t tile, uint32_t bx, uint32_t by) {
    const uint32_t mask = tile - 1u;   /* tile is a power of two */
    const uint32_t morton = (pvz2_etc1_spread(bx & mask) << 1) | pvz2_etc1_spread(by & mask);
    uint32_t shift = 0;
    while ((1u << shift) < tile) ++shift;
    return (morton + ((bx >> shift) + (by >> shift)) * tile * tile) * 8u;
}

/* Copy blocks_w x blocks_h source blocks (row-major, GL byte order) to block
 * position (bx, by) of a width x height native texture at dst. */
static inline void pvz2_etc1_write_blocks(uint8_t *dst, uint32_t width, uint32_t height,
                                          uint32_t bx, uint32_t by,
                                          uint32_t blocks_w, uint32_t blocks_h,
                                          const uint8_t *src) {
    const uint32_t tile = pvz2_etc1_tile_blocks(width, height);
    for (uint32_t y = 0; y < blocks_h; ++y) {
        for (uint32_t x = 0; x < blocks_w; ++x) {
            const uint8_t *s = src + ((size_t)y * blocks_w + x) * 8u;
            uint8_t *d = dst + pvz2_etc1_block_offset(tile, bx + x, by + y);
            d[0] = s[3]; d[1] = s[2]; d[2] = s[1]; d[3] = s[0];
            d[4] = s[7]; d[5] = s[6]; d[6] = s[5]; d[7] = s[4];
        }
    }
}
#endif
