/* Host verification of reimpl/fastdiv.c against native division. */
#define PVZ2_FASTDIV_HOST_TEST 1
#include "reimpl/fastdiv.h"
#include <stdio.h>
#include <stdint.h>
#include <stdlib.h>
static unsigned long fallbacks;
static uint32_t umod(uint32_t n, uint32_t d) { ++fallbacks; return n % d; }
static int32_t smod(int32_t n, int32_t d) { ++fallbacks; return (d == -1) ? 0 : n % d; }
static uint32_t udiv(uint32_t n, uint32_t d) { ++fallbacks; return n / d; }
static int32_t sdiv(int32_t n, int32_t d) { ++fallbacks; return (d == -1 && n == INT32_MIN) ? INT32_MIN : n / d; }
static uint64_t s = 0x9E3779B97F4A7C15ull;
static uint32_t rnd(void) { s ^= s << 13; s ^= s >> 7; s ^= s << 17; return (uint32_t)s; }
static int check(uint32_t n, uint32_t d) {
    if (!d) return 0;
    if (pvz2_aeabi_uidiv(n, d) != n / d || pvz2_umodsi3(n, d) != n % d) {
        printf("FAIL unsigned n=%u d=%u\n", n, d); return 1;
    }
    int32_t sn = (int32_t)n, sd = (int32_t)d;
    if (sd == -1 && sn == INT32_MIN) return 0; /* UB in C; helpers fall back */
    if (pvz2_aeabi_idiv(sn, sd) != sn / sd || pvz2_modsi3(sn, sd) != sn % sd) {
        printf("FAIL signed n=%d d=%d got q=%d r=%d\n", sn, sd, pvz2_aeabi_idiv(sn, sd), pvz2_modsi3(sn, sd)); return 1;
    }
    return 0;
}
int main(void) {
    pvz2_fastdiv_set_fallbacks(umod, smod, udiv, sdiv);
    static const uint32_t edge[] = {0, 1, 2, 3, 5, 7, 10, 97, 641, 65535, 65536, 65537,
        0x7ffffffe, 0x7fffffff, 0x80000000u, 0x80000001u, 0xfffffffeu, 0xffffffffu};
    unsigned long checks = 0;
    for (unsigned i = 0; i < sizeof edge / sizeof *edge; ++i)
        for (unsigned j = 0; j < sizeof edge / sizeof *edge; ++j) { if (check(edge[i], edge[j])) return 1; ++checks; }
    for (uint32_t d = 1; d < 70000; ++d)
        for (unsigned k = 0; k < 40; ++k) { if (check(rnd(), d) || check(d * k, d) || check(d * k - 1, d)) return 1; checks += 3; }
    for (unsigned long i = 0; i < 4000000; ++i) {
        uint32_t d = rnd() >> (rnd() & 31);
        if (check(rnd(), d)) return 1;
        ++checks;
    }
    printf("PASS fastdiv: %lu checks, %lu fallbacks\n", checks, fallbacks);
    return 0;
}
