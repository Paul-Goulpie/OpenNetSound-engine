// SPDX-License-Identifier: MIT
//! Real-time core of the audio engine (ADR-0002), translation of
//! `c/core/engine.c`: the platform layer calls it once per period and hands it
//! the received packets; it calls back to send packets.
//!
//! Matrix inputs: the hw capture channels, then the received streams.
//! Matrix outputs: the hw playback channels, then the sent streams.

use crate::asrc::Asrc;
use crate::jitter_buffer::{self as jb, JitterBuffer, Store};
use crate::matrix::Matrix;
use crate::rtp;

pub const MAX_HW: usize = 8;
pub const MAX_RX: usize = 16;
pub const MAX_TX: usize = 16;
pub const MAX_FRAMES: usize = 64;
pub const MAX_PACKET: usize = rtp::HEADER_LEN + 3 * jb::MAX_LINEAR as usize;

const TO_FLOAT: f32 = 1.0 / 2_147_483_648.0;
const FROM_FLOAT: f32 = 2_147_483_648.0;

#[inline]
fn to_int(v: f32) -> i32 {
    if v >= 1.0 {
        i32::MAX
    } else if v <= -1.0 {
        i32::MIN
    } else {
        (v * FROM_FLOAT) as i32
    }
}

pub struct Rx<'s> {
    pub jb: JitterBuffer<'s>,
    asrc: Asrc,
}

pub struct Tx {
    rtp: rtp::Stream,
    packet: usize, // samples per packet
    fill: usize,   // samples waiting in pcm
    ts: u32,       // timestamp of pcm[0]
    pcm: [i32; jb::MAX_LINEAR as usize],
}

#[derive(Debug, PartialEq, Eq)]
pub enum Error {
    Range,
}

pub struct Engine<'s> {
    fs_hz: u32,
    frames: usize,
    hw: usize,
    position: u32,
    pub matrix: Matrix,
    rx: [Option<Rx<'s>>; MAX_RX],
    tx: [Option<Tx>; MAX_TX],
    inp: [[f32; MAX_FRAMES]; MAX_HW + MAX_RX],
    out: [[f32; MAX_FRAMES]; MAX_HW + MAX_TX],
    packet: [u8; MAX_PACKET],
}

impl<'s> Engine<'s> {
    pub fn new(fs_hz: u32, frames: usize, hw: usize) -> Result<Self, Error> {
        if frames == 0 || frames > MAX_FRAMES || hw > MAX_HW {
            return Err(Error::Range);
        }
        Ok(Engine {
            fs_hz,
            frames,
            hw,
            position: 0,
            matrix: Matrix::new(hw + MAX_RX, hw + MAX_TX),
            rx: [const { None }; MAX_RX],
            tx: [const { None }; MAX_TX],
            inp: [[0.0; MAX_FRAMES]; MAX_HW + MAX_RX],
            out: [[0.0; MAX_FRAMES]; MAX_HW + MAX_TX],
            packet: [0; MAX_PACKET],
        })
    }

    /// Frames processed since the start
    pub fn position(&self) -> u32 {
        self.position
    }

    pub fn rx(&mut self, rx: usize) -> Option<&mut Rx<'s>> {
        self.rx.get_mut(rx)?.as_mut()
    }

    /// Received stream `rx` (matrix input hw + rx): bytes 2 (L16) or 3 (L24),
    /// latency from the sender timestamp to the converter output and delay of
    /// the output (playback buffer and converter), in samples.
    pub fn rx_open(
        &mut self,
        rx: usize,
        store: &'s mut Store,
        bytes: u32,
        latency: u32,
        out_delay: u32,
    ) -> Result<(), Error> {
        if rx >= MAX_RX {
            return Err(Error::Range);
        }
        let mut j = JitterBuffer::new(store, self.fs_hz, self.frames as u32, bytes);
        // The resampler reads one sample before its position
        j.set_out_delay(out_delay + 1);
        j.set_latency(latency, self.frames as u32);
        self.rx[rx] = Some(Rx { jb: j, asrc: Asrc::new(0) });
        Ok(())
    }

    pub fn rx_close(&mut self, rx: usize) {
        if rx < MAX_RX {
            self.rx[rx] = None;
        }
    }

    /// Sent stream `tx` (matrix output hw + tx), `packet` samples per packet
    pub fn tx_open(
        &mut self,
        tx: usize,
        ssrc: u32,
        payload_type: u8,
        bytes: u32,
        packet: usize,
        first_ts: u32,
    ) -> Result<(), Error> {
        if tx >= MAX_TX || packet == 0 || packet > jb::MAX_LINEAR as usize {
            return Err(Error::Range);
        }
        self.tx[tx] = Some(Tx {
            rtp: rtp::Stream {
                ssrc,
                seq: 0,
                payload_type,
                bytes: if bytes == 3 { 3 } else { 2 },
            },
            packet,
            fill: 0,
            ts: first_ts,
            pcm: [0; jb::MAX_LINEAR as usize],
        });
        Ok(())
    }

    pub fn tx_close(&mut self, tx: usize) {
        if tx < MAX_TX {
            self.tx[tx] = None;
        }
    }

    /// A datagram for received stream `rx`, between two periods
    pub fn receive(&mut self, rx: usize, data: &[u8]) {
        let Some(Some(r)) = self.rx.get_mut(rx) else {
            return;
        };
        match rtp::parse(data) {
            // Between two periods: the arrival time is the start of the next one
            Some(pkt) => r.jb.rx(&pkt, r.asrc.rd(), 0.0, None),
            None => r.jb.stats_mut().malformed += 1,
        }
    }

    /// One period: `frames` frames of `hw` interleaved full scale samples each
    /// way. `send(tx, packet)` is called for each packet to send.
    pub fn process<F: FnMut(usize, &[u8])>(
        &mut self,
        capture: &[i32],
        playback: &mut [i32],
        mut send: F,
    ) {
        let frames = self.frames;
        let hw = self.hw;

        for c in 0..hw {
            for (f, d) in self.inp[c][..frames].iter_mut().enumerate() {
                *d = capture[f * hw + c] as f32 * TO_FLOAT;
            }
        }

        for (i, slot) in self.rx.iter_mut().enumerate() {
            let dst = &mut self.inp[hw + i][..frames];
            match slot {
                None => dst.fill(0.0),
                Some(r) => {
                    let rd = r.asrc.run(r.jb.ring(), jb::MASK, r.jb.ppm(), dst);
                    r.jb.tick(rd);
                }
            }
        }

        self.matrix.run(&self.inp, &mut self.out, frames);

        for c in 0..hw {
            for (f, s) in self.out[c][..frames].iter().enumerate() {
                playback[f * hw + c] = to_int(*s);
            }
        }

        for (t, slot) in self.tx.iter_mut().enumerate() {
            let Some(tx) = slot else { continue };
            for s in &self.out[hw + t][..frames] {
                tx.pcm[tx.fill] = to_int(*s);
                tx.fill += 1;
                if tx.fill == tx.packet {
                    let len = tx.rtp.build(&mut self.packet, tx.ts, &tx.pcm[..tx.packet]);
                    send(t, &self.packet[..len]);
                    tx.ts = tx.ts.wrapping_add(tx.packet as u32);
                    tx.fill = 0;
                }
            }
        }
        self.position = self.position.wrapping_add(frames as u32);
    }
}
