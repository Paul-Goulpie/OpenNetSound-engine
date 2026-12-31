// SPDX-License-Identifier: MIT
#include "asrc.h"

#define SCALE (1.0f / 2147483648.0f)

void asrc_init(asrc_t *a, uint32_t rd)
{
    a->pos  = rd + 1u;
    a->frac = 0;
}

uint32_t asrc_run(asrc_t *a, const int32_t *ring, uint32_t mask, float ppm, float *out,
                  uint32_t n)
{
    /* Step in Q32: 1 + ppm * 1e-6, ppm is at most a few hundred. Single
       precision only: the FPU of the Cortex-M4 has no double. */
    const int64_t  delta = (int64_t)(ppm * 4294.967296f);
    const uint64_t step  = (uint64_t)((int64_t)1 << 32) + (uint64_t)delta;
    uint32_t pos  = a->pos;
    uint64_t frac = a->frac;

    for (uint32_t k = 0; k < n; k++) {
        const float x0 = (float)ring[(pos - 1u) & mask] * SCALE;
        const float x1 = (float)ring[pos & mask] * SCALE;
        const float x2 = (float)ring[(pos + 1u) & mask] * SCALE;
        const float x3 = (float)ring[(pos + 2u) & mask] * SCALE;
        const float t  = (float)(uint32_t)frac * (1.0f / 4294967296.0f);

        /* Catmull-Rom spline through x1 and x2 */
        const float c1 = 0.5f * (x2 - x0);
        const float c2 = x0 - 2.5f * x1 + 2.0f * x2 - 0.5f * x3;
        const float c3 = 0.5f * (x3 - x0) + 1.5f * (x1 - x2);
        out[k] = ((c3 * t + c2) * t + c1) * t + x1;

        frac += step;
        pos += (uint32_t)(frac >> 32);
        frac &= 0xFFFFFFFFu;
    }
    a->pos  = pos;
    a->frac = (uint32_t)frac;
    return asrc_rd(a);
}
