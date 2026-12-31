// SPDX-License-Identifier: MIT
//! Real-time core of the OpenNetSound audio engine, Rust version of the
//! prototype (`docs/prototype.md`): a translation of the C core in `c/core`,
//! without the standard library nor allocation, so that it can run on the
//! Cortex-M4 (ADR-0006). The host tests check that it computes exactly the same
//! samples as the C one.
#![cfg_attr(not(test), no_std)]

pub mod asrc;
pub mod engine;
pub mod jitter_buffer;
pub mod matrix;
pub mod rtp;
pub mod spsc;
