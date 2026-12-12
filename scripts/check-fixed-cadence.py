#!/usr/bin/env python3
"""Simulate the production vblank pacer against vitaGL's display-queue model
(59.94 Hz, swap interval 2) and the production CPU power policy."""
from pathlib import Path
import subprocess, tempfile
r = Path(__file__).resolve().parents[1]
with tempfile.TemporaryDirectory() as tmp:
    w = Path(tmp)
    (w/'check.c').write_text(r'''
#include <assert.h>
#include <math.h>
#include <stdio.h>
#include <stdint.h>
#include "utils/vblank_pacer.h"
#include "utils/power_policy.h"

/* Time in vblanks. The display callback sets the frame for the next vblank,
 * then waits for PVZ2_VBLANKS_PER_FRAME vblank starts (vitaGL gxm.c). */
typedef struct { double cb_free; double shown; uint32_t base; } Display;
static uint32_t vc(const Display *d, double t) { return d->base + (uint32_t)floor(t); }
static double present(Display *d, double ready, double *held) {
    double start = ready > d->cb_free ? ready : d->cb_free;
    double shown = floor(start) + 1.0;
    *held = d->shown >= 0 ? shown - d->shown : 2.0;
    d->shown = shown;
    d->cb_free = floor(start) + PVZ2_VBLANKS_PER_FRAME;
    return shown;
}
static unsigned rng = 12345;
static double frand(void) { rng = rng * 1103515245u + 12345u; return (rng >> 8) / 16777216.0; }

static void run(uint32_t base, double work_lo, double work_hi, double gpu_tail, int expect_exact,
                unsigned *short_frames, unsigned *long_frames, double *max_latency) {
    Display d = {.cb_free = 0, .shown = -1, .base = base};
    Pvz2VblankPacer p = {0};
    double t = 0.25;
    *short_frames = *long_frames = 0; *max_latency = 0;
    for (unsigned i = 0; i < 200000; ++i) {
        double begin = t;                         /* input sampled here */
        t += work_lo + (work_hi - work_lo) * frand();
        unsigned wait = pvz2_vblank_wait(&p, vc(&d, t));
        assert(wait <= PVZ2_VBLANKS_PER_FRAME);
        if (wait) t = floor(t) + wait;            /* WaitVblankStartMulti */
        double held, shown = present(&d, t + gpu_tail, &held);
        if (i > 2) {
            assert(held >= PVZ2_VBLANKS_PER_FRAME);   /* never a 1-vblank frame */
            if (held < 2.0) ++*short_frames;
            if (held > 2.0) ++*long_frames;
            if (expect_exact) assert(held == 2.0);
        }
        if (shown - begin > *max_latency) *max_latency = shown - begin;
    }
}

int main(void) {
    unsigned s, l; double lat;
    /* Steady game (work up to 1.9 vblanks = 31.7 ms), near the 2^32 wrap. */
    run(UINT32_MAX - 1000, 0.3, 1.9, 0.4, 1, &s, &l, &lat);
    assert(lat <= 4.0);                          /* no queue build-up */
    printf("steady: every frame held exactly 2 vblanks; max input->display %.2f vblanks\n", lat);
    /* Long GPU tail: still exact, the display just runs one vblank behind. */
    run(7, 0.3, 1.5, 1.4, 1, &s, &l, &lat);
    assert(lat <= 5.0);
    /* Overloaded scenes: late frames hold 3+ vblanks, never fewer than 2,
     * and the schedule recovers without catch-up bursts. */
    run(0, 1.0, 2.6, 0.3, 0, &s, &l, &lat);
    assert(s == 0 && l > 0 && lat <= 6.0);
    printf("overload: %u late frames held longer, none shorter; max latency %.2f vblanks\n", l, lat);

    /* A late frame presents immediately and reschedules from there. */
    Pvz2VblankPacer p = {0};
    assert(pvz2_vblank_wait(&p, 100) == 0 && p.target == 102);
    assert(pvz2_vblank_wait(&p, 101) == 1 && p.target == 104);
    assert(pvz2_vblank_wait(&p, 109) == 0 && p.target == 111);
    assert(pvz2_vblank_wait(&p, 109) == 2);      /* early: wait the full period */
    assert(pvz2_vblank_wait(&p, 5) == 0);        /* counter reset: no long wait */

    /* Power policy at the vblank-locked frame time (2 vblanks = 33367 us). */
    Pvz2PowerPolicy power = {.mhz = 444, .ceiling_mhz = 444, .floor_mhz = 222, .next_reduce = 10000000};
    uint64_t now = 0;
    for (unsigned i = 0; i < 1000; i++) { now += 33367; pvz2_power_step(&power, now, 8000, 33367); }
    assert(power.mhz == 222);
    now += 40000; assert(pvz2_power_step(&power, now, 26000, 40000) == 444);
    for (unsigned i = 0; i < 100000; i++) { now += 33367; assert(pvz2_power_step(&power, now, 18000, 33367) != 222); }
    puts("PASS: vblank-locked 30 FPS cadence; held frames never shorter than 2 vblanks; power policy stable at 33.367 ms");
    return 0;
}
''')
    subprocess.run(['gcc', '-O2', '-Wall', '-I' + str(r/'vita/direct/source'), str(w/'check.c'), '-lm',
                    '-o', str(w/'check.exe')], check=True)
    subprocess.run([str(w/'check.exe')], check=True, timeout=60)
