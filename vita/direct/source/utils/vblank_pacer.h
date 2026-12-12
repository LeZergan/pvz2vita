#ifndef PVZ2_VBLANK_PACER_H
#define PVZ2_VBLANK_PACER_H
/* 30 FPS on the Vita's 59.94 Hz display is one frame per two vblanks.
 *
 * vitaGL's display queue already holds every frame for at least the swap
 * interval (two vblanks). This pacer also releases each frame on a vblank
 * boundary, so the CPU stays phase-locked to the display instead of drifting
 * against a 33.333 ms timer (two vblanks are 33.367 ms): the queue never
 * fills up (no added input latency) and no frame is shown for one or three
 * vblanks while the game keeps up. A late frame presents at once and starts
 * a new schedule, never a burst of catch-up frames. */
#include <stdint.h>

#define PVZ2_VBLANKS_PER_FRAME 2u

typedef struct {
    uint32_t target;
    int started;
} Pvz2VblankPacer;

/* vcount: the display's current vblank counter (wraps at 2^32). Returns the
 * number of vblank starts to wait for before presenting; 0 = present now. */
static inline unsigned pvz2_vblank_wait(Pvz2VblankPacer *p, uint32_t vcount) {
    unsigned wait = 0;
    if (p->started) {
        const int32_t ahead = (int32_t)(p->target - vcount);
        if (ahead > 0 && ahead <= (int32_t)PVZ2_VBLANKS_PER_FRAME) wait = (unsigned)ahead;
    }
    p->target = vcount + wait + PVZ2_VBLANKS_PER_FRAME;
    p->started = 1;
    return wait;
}
#endif
