// SPDX-License-Identifier: MIT
/*
 * Gain matrix of the patch model (ADR-0011): every output is a weighted sum
 * of the inputs. Planar buffers of float samples, full scale 1.0. Portable,
 * no dependency.
 *
 * A gain change takes effect on the next period; the control side writes the
 * gains between two periods (the engine applies its commands at the start of
 * a period).
 */
#ifndef ONS_MATRIX_H
#define ONS_MATRIX_H

#include <stdint.h>

#define MATRIX_MAX_IN  32u
#define MATRIX_MAX_OUT 32u

typedef struct {
    uint32_t n_in;
    uint32_t n_out;
    float    gain[MATRIX_MAX_OUT][MATRIX_MAX_IN];
    /* inputs used by each output, so that a sparse matrix costs little */
    uint8_t  used[MATRIX_MAX_OUT][MATRIX_MAX_IN];
    uint32_t n_used[MATRIX_MAX_OUT];
} matrix_t;

void matrix_init(matrix_t *m, uint32_t n_in, uint32_t n_out);
void matrix_set(matrix_t *m, uint32_t out, uint32_t in, float gain);

/* in[i] and out[o]: 'frames' samples each */
void matrix_run(const matrix_t *m, const float *const *in, float *const *out, uint32_t frames);

#endif
