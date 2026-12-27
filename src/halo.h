/*
 * Halo for the per-pixel partial update. A partial update drives only the pixels that change; ink
 * that spread slightly over a letter's edge then stays in the white pixels next to it and shows as
 * an outline once the letter is gone. So unchanged white pixels directly next to a driven pixel
 * (all 8 neighbours) are driven to white as well. Rows are HALO_ROW bytes, 1 bit per pixel, MSB
 * first. Portable.
 */
#ifndef HALO_H
#define HALO_H

#include <stdint.h>

#define HALO_ROW 21

/* prev/cur/next: the driven (changing) pixels of three neighbouring rows, zero beyond the picture.
 * nb, ob: new and old black plane, red: new red plane of the middle row.
 * hold: on entry 1 = pixel stays undriven; halo pixels are cleared so they are driven (to white). */
static inline void halo_apply(const uint8_t *prev, const uint8_t *cur, const uint8_t *next,
                              const uint8_t *nb, const uint8_t *ob, const uint8_t *red, uint8_t *hold)
{
    uint8_t left = 0, v = (uint8_t)(prev[0] | cur[0] | next[0]);
    for (int i = 0; i < HALO_ROW; i++) {
        uint8_t right = i + 1 < HALO_ROW ? (uint8_t)(prev[i + 1] | cur[i + 1] | next[i + 1]) : 0;
        uint8_t near = (uint8_t)(v | (v << 1) | (v >> 1) | (left << 7) | (right >> 7));
        hold[i] &= (uint8_t)~(near & ~(nb[i] | ob[i] | red[i]));
        left = v;
        v = right;
    }
}

#endif
