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

#if defined(__ARM_NEON)
#include <arm_neon.h>
#endif

/*
 * Sum of the used inputs for a block of frames, in registers: no store between
 * two inputs, and several independent additions to hide the latency of the
 * FPU. The order of the operations is the one of a simple loop, so the result
 * is the same to the bit (NEON, where there is one, only flushes denormals to
 * zero).
 */
#if !defined(__ARM_NEON)
#define BLOCK 8u

static void sum_block(const matrix_t *m, uint32_t o, const float *const *in, float *dst,
                      uint32_t f0)
{
    const uint32_t n  = m->n_used[o];
    const uint32_t i0 = m->used[o][0];
    const float    g0 = m->gain[o][i0];
    float acc[BLOCK];

#pragma GCC unroll 8
    for (uint32_t j = 0; j < BLOCK; j++) {
        acc[j] = g0 * in[i0][f0 + j];
    }
    for (uint32_t k = 1; k < n; k++) {
        const uint32_t i = m->used[o][k];
        const float    g = m->gain[o][i];
        const float   *src = in[i] + f0;
#pragma GCC unroll 8
        for (uint32_t j = 0; j < BLOCK; j++) {
            acc[j] += g * src[j];
        }
    }
#pragma GCC unroll 8
    for (uint32_t j = 0; j < BLOCK; j++) {
        dst[f0 + j] = acc[j];
    }
}

#else
/* 4 * nq frames from f0, nq from 1 to 4 */
static inline __attribute__((always_inline)) void
sum_neon(const matrix_t *m, uint32_t o, const float *const *in, float *dst, uint32_t f0,
         const uint32_t nq)
{
    const uint32_t n  = m->n_used[o];
    const uint32_t i0 = m->used[o][0];
    const float    g0 = m->gain[o][i0];
    float32x4_t acc[4];

#pragma GCC unroll 4
    for (uint32_t q = 0; q < nq; q++) {
        acc[q] = vmulq_n_f32(vld1q_f32(in[i0] + f0 + 4u * q), g0);
    }
    for (uint32_t k = 1; k < n; k++) {
        const uint32_t i = m->used[o][k];
        const float    g = m->gain[o][i];
        const float   *src = in[i] + f0;
#pragma GCC unroll 4
        for (uint32_t q = 0; q < nq; q++) {
            acc[q] = vmlaq_n_f32(acc[q], vld1q_f32(src + 4u * q), g);
        }
    }
#pragma GCC unroll 4
    for (uint32_t q = 0; q < nq; q++) {
        vst1q_f32(dst + f0 + 4u * q, acc[q]);
    }
}
#endif

void matrix_run(const matrix_t *m, const float *const *in, float *const *out, uint32_t frames)
{
    for (uint32_t o = 0; o < m->n_out; o++) {
        float *dst = out[o];
        uint32_t n = m->n_used[o];
        if (n == 0u) {
            memset(dst, 0, frames * sizeof(*dst));
            continue;
        }
        uint32_t f = 0;
#if defined(__ARM_NEON)
        for (; f + 16u <= frames; f += 16u) {
            sum_neon(m, o, in, dst, f, 4u);
        }
        if (f + 8u <= frames) {
            sum_neon(m, o, in, dst, f, 2u);
            f += 8u;
        }
        if (f + 4u <= frames) {
            sum_neon(m, o, in, dst, f, 1u);
            f += 4u;
        }
#else
        for (; f + BLOCK <= frames; f += BLOCK) {
            sum_block(m, o, in, dst, f);
        }
#endif
        /* The remaining frames, one at a time */
        for (; f < frames; f++) {
            const uint32_t i0  = m->used[o][0];
            float          acc = m->gain[o][i0] * in[i0][f];
            for (uint32_t k = 1; k < n; k++) {
                const uint32_t i = m->used[o][k];
                acc += m->gain[o][i] * in[i][f];
            }
            dst[f] = acc;
        }
    }
}
