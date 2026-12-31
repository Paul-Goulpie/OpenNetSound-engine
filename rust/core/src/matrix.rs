// SPDX-License-Identifier: MIT
//! Gain matrix of the patch model (ADR-0011): every output is a weighted sum
//! of the inputs. Planar buffers of float samples, full scale 1.0.

pub const MAX_IN: usize = 32;
pub const MAX_OUT: usize = 32;

pub struct Matrix {
    n_in: usize,
    n_out: usize,
    gain: [[f32; MAX_IN]; MAX_OUT],
    /// Inputs used by each output, so that a sparse matrix costs little
    used: [[u8; MAX_IN]; MAX_OUT],
    n_used: [usize; MAX_OUT],
}

impl Matrix {
    pub fn new(n_in: usize, n_out: usize) -> Self {
        Matrix {
            n_in: n_in.min(MAX_IN),
            n_out: n_out.min(MAX_OUT),
            gain: [[0.0; MAX_IN]; MAX_OUT],
            used: [[0; MAX_IN]; MAX_OUT],
            n_used: [0; MAX_OUT],
        }
    }

    pub fn set(&mut self, out: usize, inp: usize, gain: f32) {
        if out >= self.n_out || inp >= self.n_in {
            return;
        }
        self.gain[out][inp] = gain;
        let mut n = 0;
        for i in 0..self.n_in {
            if self.gain[out][i] != 0.0 {
                self.used[out][n] = i as u8;
                n += 1;
            }
        }
        self.n_used[out] = n;
    }

    pub fn inputs_used(&self, out: usize) -> usize {
        self.n_used[out]
    }

    /// inp[i] and out[o]: `frames` samples each
    pub fn run<const N: usize>(&self, inp: &[[f32; N]], out: &mut [[f32; N]], frames: usize) {
        for (o, dst) in out.iter_mut().enumerate().take(self.n_out) {
            let dst = &mut dst[..frames];
            let n = self.n_used[o];
            if n == 0 {
                dst.fill(0.0);
                continue;
            }
            let i0 = usize::from(self.used[o][0]);
            let g0 = self.gain[o][i0];
            for (d, s) in dst.iter_mut().zip(&inp[i0][..frames]) {
                *d = g0 * *s;
            }
            for &i in &self.used[o][1..n] {
                let i = usize::from(i);
                let g = self.gain[o][i];
                for (d, s) in dst.iter_mut().zip(&inp[i][..frames]) {
                    *d += g * *s;
                }
            }
        }
    }
}
