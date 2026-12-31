// SPDX-License-Identifier: MIT
/*
 * Asynchronous sample rate converter of a received stream (ADR-0003): reads
 * the ring of a jitter buffer at 1 + ppm * 1e-6 input samples per output
 * sample, the drift the jitter buffer recovered. Cubic (Catmull-Rom)
 * interpolation on 4 input samples: x[i-1] .. x[i+2] around the read
 * position i + frac. Portable, no dependency.
 */
#ifndef ONS_ASRC_H
#define ONS_ASRC_H

#include <stdint.h>

typedef struct {
    uint32_t pos;  /* integer part of the read position: x[pos] .. x[pos + 1] */
    uint32_t frac; /* fractional part, Q32 */
} asrc_t;

/* rd: first position the converter reads, the jitter buffer reader position */
void asrc_init(asrc_t *a, uint32_t rd);

/*
 * n output samples, full scale 1.0, from a ring of 'mask' + 1 samples (a
 * power of two). Returns the new reader position: the oldest sample the next
 * call reads.
 */
uint32_t asrc_run(asrc_t *a, const int32_t *ring, uint32_t mask, float ppm, float *out,
                  uint32_t n);

/* Reader position: the oldest sample the next call reads */
static inline uint32_t asrc_rd(const asrc_t *a)
{
    return a->pos - 1u;
}

#endif
