// SPDX-License-Identifier: MIT
#include "matrix.h"

#include <string.h>

void matrix_init(matrix_t *m, uint32_t n_in, uint32_t n_out)
{
    memset(m, 0, sizeof(*m));
    m->n_in  = n_in > MATRIX_MAX_IN ? MATRIX_MAX_IN : n_in;
    m->n_out = n_out > MATRIX_MAX_OUT ? MATRIX_MAX_OUT : n_out;
}

void matrix_set(matrix_t *m, uint32_t out, uint32_t in, float gain)
{
    if (out >= m->n_out || in >= m->n_in) {
        return;
    }
    m->gain[out][in] = gain;
    uint32_t n = 0;
    for (uint32_t i = 0; i < m->n_in; i++) {
        if (m->gain[out][i] != 0.0f) {
            m->used[out][n++] = (uint8_t)i;
        }
    }
    m->n_used[out] = n;
}

void matrix_run(const matrix_t *m, const float *const *in, float *const *out, uint32_t frames)
{
    for (uint32_t o = 0; o < m->n_out; o++) {
        float *dst = out[o];
        uint32_t n = m->n_used[o];
        if (n == 0u) {
            memset(dst, 0, frames * sizeof(*dst));
            continue;
        }
        const uint32_t i0 = m->used[o][0];
        const float    g0 = m->gain[o][i0];
        for (uint32_t f = 0; f < frames; f++) {
            dst[f] = g0 * in[i0][f];
        }
        for (uint32_t k = 1; k < n; k++) {
            const uint32_t i = m->used[o][k];
            const float    g = m->gain[o][i];
            const float   *src = in[i];
            for (uint32_t f = 0; f < frames; f++) {
                dst[f] += g * src[f];
            }
        }
    }
}
