// SPDX-License-Identifier: MIT
//! Asynchronous sample rate converter of a received stream (ADR-0003): reads
//! the ring of a jitter buffer at 1 + ppm * 1e-6 input samples per output
//! sample, the drift the jitter buffer recovered. Cubic (Catmull-Rom)
//! interpolation on 4 input samples: x[i-1] .. x[i+2] around the read
//! position i + frac.

const SCALE: f32 = 1.0 / 2_147_483_648.0;

#[derive(Clone, Copy, Debug, Default)]
pub struct Asrc {
    /// Integer part of the read position: x[pos] .. x[pos + 1]
    pos: u32,
    /// Fractional part, Q32
    frac: u32,
}

impl Asrc {
    /// rd: first position the converter reads, the jitter buffer reader position
    pub fn new(rd: u32) -> Self {
        Asrc { pos: rd.wrapping_add(1), frac: 0 }
    }

    /// Reader position: the oldest sample the next call reads
    #[inline]
    pub fn rd(&self) -> u32 {
        self.pos.wrapping_sub(1)
    }

    /// out.len() output samples, full scale 1.0, from a ring of mask + 1
    /// samples (a power of two). Returns the new reader position.
    pub fn run(&mut self, ring: &[i32], mask: u32, ppm: f32, out: &mut [f32]) -> u32 {
        // Step in Q32: 1 + ppm * 1e-6, ppm is at most a few hundred. Single
        // precision only, like the C core.
        #[allow(clippy::excessive_precision)] // the same constant as the C core
        let delta = (ppm * 4294.967296f32) as i64;
        let step = (1u64 << 32).wrapping_add(delta as u64);
        let mut pos = self.pos;
        let mut frac = u64::from(self.frac);
        let at = |p: u32| ring[(p & mask) as usize] as f32 * SCALE;

        for o in out.iter_mut() {
            let x0 = at(pos.wrapping_sub(1));
            let x1 = at(pos);
            let x2 = at(pos.wrapping_add(1));
            let x3 = at(pos.wrapping_add(2));
            let t = (frac as u32) as f32 * (1.0 / 4_294_967_296.0);

            // Catmull-Rom spline through x1 and x2
            let c1 = 0.5 * (x2 - x0);
            let c2 = x0 - 2.5 * x1 + 2.0 * x2 - 0.5 * x3;
            let c3 = 0.5 * (x3 - x0) + 1.5 * (x1 - x2);
            *o = ((c3 * t + c2) * t + c1) * t + x1;

            frac = frac.wrapping_add(step);
            pos = pos.wrapping_add((frac >> 32) as u32);
            frac &= 0xFFFF_FFFF;
        }
        self.pos = pos;
        self.frac = frac as u32;
        self.rd()
    }
}
