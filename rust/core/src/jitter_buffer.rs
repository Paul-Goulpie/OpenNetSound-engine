// SPDX-License-Identifier: MIT
//! Jitter buffer with adaptive clock recovery, one mono stream: translation
//! of `c/core/jitter_buffer.c` (from the STM32 RTP receiver project of the same
//! author). The recovered drift (ppm) drives the resampler that reads the ring.
//!
//! All positions are absolute 32-bit sample counters, with wrapping
//! arithmetic; the ring index is the position modulo SIZE. `rd` is the oldest
//! position the reader may still read: the resampler reads GUARD cells from
//! there.

use crate::rtp;
use core::f32::consts::TAU;
use libm::{fabsf, fmaxf, fminf, rintf, sinf};

pub const SIZE: usize = 16384; // samples, power of two
pub const MASK: u32 = SIZE as u32 - 1;
pub const MAX_AHEAD: u32 = SIZE as u32 / 2; // furthest writable position
pub const HISTORY: u32 = SIZE as u32 - MAX_AHEAD - 1; // played samples still readable
pub const MAX_PACKET: u32 = 2880; // 60 ms at 48 kHz, longest Opus frame
pub const MAX_LINEAR: u32 = 240; // 5 ms of L16 or L24
pub const GUARD: u32 = 4; // cells the resampler reads from rd: never written again
pub const RAMP: u32 = 32; // fade-in length after a gap, in samples
pub const LATENCY_MAX: u32 = 4800; // 100 ms

// Cell state: bits 1..0 = kind, bits 7..2 = fade-in samples left after this cell.
const CELL_EMPTY: u8 = 0;
const CELL_REAL: u8 = 1;
const CELL_FILL: u8 = 2; // concealment
const CELL_SYNTH: u8 = 3; // synthetic samples
const RAMP_SYNTH: u32 = 63; // instead of the count, to recognize them after playback

#[inline]
fn kind(c: u8) -> u8 {
    c & 3
}

#[inline]
fn cell_ramp(c: u8) -> u32 {
    let r = u32::from(c >> 2);
    if r == RAMP_SYNTH { 0 } else { r }
}

const HORIZON_EXTRA: u32 = GUARD + 4; // finalized cells beyond the next period
const TIMEOUT_MS: u32 = 100; // silence after which the stream is stopped,
const TIMEOUT_PACKETS: u32 = 4; // at least this number of packets
const LATE_RESYNC_MS: u32 = 10; // sustained lateness before a resync
const LEVEL_ERR_MAX: f32 = 64.0; // samples, or half of the target if it is more
const MARGIN_FLOOR: f32 = 2.0; // samples
const MEDIA_ERR_MAX: f32 = 8.0; // samples: beyond, jump instead of sliding
const MEDIA_AGREE_S: u32 = 2; // before leaving the adaptive mode

// Loop gains, see the C version
const FILTER_TAU_S: f32 = 0.25;
const ACQ_TIME_S: u32 = 8;
const KP_ACQ: f32 = 40.0;
const KI_ACQ: f32 = 19.2;
const KP_TRACK: f32 = 10.0;
const KI_TRACK: f32 = 1.2;
const PPM_MAX: f32 = 300.0;

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum Resync {
    None,
    Start,  // first packet of a stream
    Ssrc,   // sender restarted
    TsJump, // timestamp far outside of the window
    Late,   // packets keep arriving too late
    Level,  // filtered margin out of range
    User,   // configuration changed
    Media,  // alignment on the media clock
}

impl Resync {
    pub fn name(self) -> &'static str {
        match self {
            Resync::None => "none",
            Resync::Start => "start",
            Resync::Ssrc => "ssrc",
            Resync::TsJump => "ts-jump",
            Resync::Late => "late",
            Resync::Level => "level",
            Resync::User => "config",
            Resync::Media => "media",
        }
    }
}

/// Media clock shared with the sender (PTP): 'now' as an RTP timestamp
#[derive(Clone, Copy, Debug)]
pub struct Media {
    pub ts: u32,
    pub frac: f32,
}

#[derive(Clone, Copy, Debug, Default)]
pub struct Stats {
    pub packets: u32,
    pub malformed: u32,
    pub lost: u32,      // from sequence numbers
    pub reordered: u32, // late or duplicated sequence numbers
    pub late: u32,      // packets dropped, already played
    pub samples: u32,   // samples written in the ring
    pub concealed: u32, // synthetic samples really played
    pub gaps: u32,      // number of concealment bursts played
    pub resyncs: u32,
    pub underruns: u32, // control tick ran too late
}

/// Large arrays, kept out of the jitter buffer
pub struct Store {
    pub ring: [i32; SIZE], // finalized samples, read by the resampler
    pub pcm: [i32; SIZE],  // samples as received
    pub cell: [u8; SIZE],  // cell state
}

impl Store {
    pub const fn new() -> Self {
        Store { ring: [0; SIZE], pcm: [0; SIZE], cell: [0; SIZE] }
    }
}

impl Default for Store {
    fn default() -> Self {
        Self::new()
    }
}

#[derive(Clone, Copy, Debug)]
pub struct Snapshot {
    pub stats: Stats,
    pub active: bool,
    pub tone: bool,
    pub resync_last: Resync,
    pub ssrc: u32,
    pub payload_type: u8,
    pub packet_len: u32,
    pub decode_len: u32,
    pub latency_cfg: u32,
    pub margin_min: u32,
    pub latency: f32, // current packetization + margin + output, samples
    pub target: f32,
    pub margin_f: f32,
    pub margin_lo: f32,
    pub margin_hi: f32,
    pub jitter: f32,
    pub ppm: f32,
    pub on_media: bool,
    pub media_seen: bool,
    pub media_lead: i32,
    pub phase: f32,
    pub tracking: bool,
}

fn clampf(x: f32, lo: f32, hi: f32) -> f32 {
    x.clamp(lo, hi)
}

/// x * 15 / 16 without overflow
#[inline]
fn decay(x: i32) -> i32 {
    x - x / 16
}

pub struct JitterBuffer<'s> {
    st: &'s mut Store,
    // configuration
    fs_hz: u32,
    tick: u32,
    latency: u32,
    margin_min: u32,
    out_delay: u32,
    bytes: u32,
    // ring
    walk: u32,
    released: u32,
    filled: u32,
    last: i32,
    fade: i32,
    ramp: u32,
    last_released_fill: bool,
    primed: bool,
    // stream
    active: bool,
    resync_req: Resync,
    resync_last: Resync,
    ssrc: u32,
    ts_offset: u32,
    seq_next: u16,
    ts_next: u32,
    payload_type: u8,
    packet_len: u32,
    decode_len: u32,
    last_rx: u32,
    last_write: u32,
    late_since: u32,
    late_run: bool,
    // clock recovery
    target: f32,
    margin: f32,
    margin_f: f32,
    margin_lo: f32,
    margin_hi: f32,
    jitter: f32,
    integ: f32,
    ppm: f32,
    on_media: bool,
    media_seen: bool,
    media_lead: i32,
    media_since: u32,
    media_agree: bool,
    phase_f: f32,
    locked_for: u32,
    // test tone
    tone_inc: u32,
    tone_phase: u32,
    sine: [i16; 257],

    stats: Stats,
}

impl<'s> JitterBuffer<'s> {
    /// bytes: 2 for L16, 3 for L24
    pub fn new(store: &'s mut Store, fs_hz: u32, tick: u32, bytes: u32) -> Self {
        store.ring.fill(0);
        store.pcm.fill(0);
        store.cell.fill(0);
        let mut sine = [0i16; 257];
        for (i, s) in sine.iter_mut().enumerate() {
            *s = rintf(32767.0 * sinf(i as f32 * TAU / 256.0)) as i16;
        }
        let mut jb = JitterBuffer {
            st: store,
            fs_hz,
            tick,
            latency: fs_hz / 1000,
            margin_min: if tick > GUARD + 2 { tick } else { GUARD + 2 },
            out_delay: GUARD,
            bytes: if bytes == 3 { 3 } else { 2 },
            walk: 1,
            released: 0,
            filled: 0,
            last: 0,
            fade: 0,
            ramp: 0,
            last_released_fill: false,
            primed: false,
            active: false,
            resync_req: Resync::None,
            resync_last: Resync::None,
            ssrc: 0,
            ts_offset: 0,
            seq_next: 0,
            ts_next: 0,
            payload_type: 0,
            packet_len: 0,
            decode_len: 0,
            last_rx: 0,
            last_write: 0,
            late_since: 0,
            late_run: false,
            target: 0.0,
            margin: 0.0,
            margin_f: 0.0,
            margin_lo: 0.0,
            margin_hi: 0.0,
            jitter: 0.0,
            integ: 0.0,
            ppm: 0.0,
            on_media: false,
            media_seen: false,
            media_lead: 0,
            media_since: 0,
            media_agree: false,
            phase_f: 0.0,
            locked_for: 0,
            tone_inc: 0,
            tone_phase: 0,
            sine,
            stats: Stats::default(),
        };
        jb.finalize((2 * tick).wrapping_add(HORIZON_EXTRA));
        jb
    }

    /// The finalized samples, read by the resampler
    #[inline]
    pub fn ring(&self) -> &[i32] {
        &self.st.ring
    }

    /// Recovered drift: > 0, read faster
    #[inline]
    pub fn ppm(&self) -> f32 {
        self.ppm
    }

    #[inline]
    pub fn stats(&self) -> &Stats {
        &self.stats
    }

    pub fn stats_mut(&mut self) -> &mut Stats {
        &mut self.stats
    }

    #[inline]
    fn ring_get(&self, pos: u32) -> i32 {
        self.st.ring[(pos & MASK) as usize]
    }

    #[inline]
    fn ring_put(&mut self, pos: u32, v: i32) {
        self.st.ring[(pos & MASK) as usize] = v;
    }

    fn update_target(&mut self) {
        let mut t = self.latency as i32 - (self.packet_len + self.out_delay) as i32;
        let min = (self.margin_min + self.decode_len) as i32;
        if t < min {
            t = min;
        }
        self.target = t as f32;
    }

    fn tone_sample(&mut self) -> i32 {
        let i = (self.tone_phase >> 24) as usize;
        let f = ((self.tone_phase >> 8) & 0xFFFF) as i32;
        let a = i32::from(self.sine[i]);
        let b = i32::from(self.sine[i + 1]);
        self.tone_phase = self.tone_phase.wrapping_add(self.tone_inc);
        (a + (((b - a) * f) >> 16)) << 15 // -6 dBFS
    }

    /// Finalize cells up to `end` (excluded): real samples are kept (and
    /// blended in after a gap), missing ones become an exponential decay.
    fn finalize(&mut self, end: u32) {
        while end.wrapping_sub(self.walk) as i32 > 0 {
            let pos = self.walk;
            self.walk = self.walk.wrapping_add(1);
            let idx = (pos & MASK) as usize;
            let cell = self.st.cell[idx];

            if self.tone_inc != 0 {
                self.last = self.tone_sample();
                self.ring_put(pos, self.last);
                self.ramp = 0;
                self.st.cell[idx] = CELL_REAL;
            } else if kind(cell) == CELL_REAL || kind(cell) == CELL_SYNTH {
                let mut v = self.st.pcm[idx];
                if self.ramp != 0 {
                    self.fade = decay(self.fade);
                    v = self.fade
                        + ((i64::from(v) - i64::from(self.fade))
                            * i64::from((RAMP + 1 - self.ramp) as i32)
                            / i64::from((RAMP + 1) as i32)) as i32;
                    self.ramp -= 1;
                }
                self.ring_put(pos, v);
                self.last = v;
                self.st.cell[idx] = if kind(cell) == CELL_REAL {
                    CELL_REAL | (self.ramp << 2) as u8
                } else {
                    CELL_SYNTH | (RAMP_SYNTH << 2) as u8
                };
            } else {
                self.last = decay(self.last);
                self.fade = self.last;
                self.ramp = RAMP;
                self.ring_put(pos, self.last);
                self.st.cell[idx] = CELL_FILL | (RAMP << 2) as u8;
            }
        }
    }

    /// Finalize again from `pos` because its content changed.
    fn rewind_to(&mut self, pos: u32) {
        let end = self.walk;
        if end.wrapping_sub(pos) as i32 <= 0 {
            return;
        }
        let before = pos.wrapping_sub(1);
        self.walk = pos;
        self.last = self.ring_get(before);
        self.fade = self.last;
        self.ramp = cell_ramp(self.st.cell[(before & MASK) as usize]);
        self.finalize(end);
    }

    fn release_played(&mut self, rd: u32) {
        while rd.wrapping_sub(self.released) as i32 > 0 {
            let idx = (self.released & MASK) as usize;
            let cell = self.st.cell[idx];
            let fill = kind(cell) != CELL_REAL;
            if !fill {
                self.primed = true;
            } else if self.active && self.primed {
                self.stats.concealed = self.stats.concealed.wrapping_add(1);
                if !self.last_released_fill {
                    self.stats.gaps = self.stats.gaps.wrapping_add(1);
                }
            }
            self.last_released_fill = fill;
            // Keep the fade-in count: rewind_to() may look at the cell before.
            self.st.cell[idx] = cell & !3;
            self.released = self.released.wrapping_add(1);
        }
    }

    /// How late we are on the media clock, in samples
    fn media_phase(&self, m: &Media, rd: u32, frac: f32) -> f32 {
        let whole = m
            .ts
            .wrapping_sub(self.ts_offset)
            .wrapping_sub(rd)
            .wrapping_add(self.out_delay)
            .wrapping_sub(self.latency) as i32;
        whole as f32 + m.frac - frac
    }

    /// Offset that cancels this phase, to half a sample. Returns the margin of `ts`.
    fn media_offset(&self, m: &Media, ts: u32, rd: u32, frac: f32) -> (i32, u32) {
        let part = m.frac - frac;
        let offset = m
            .ts
            .wrapping_sub(rd)
            .wrapping_add(self.out_delay)
            .wrapping_sub(self.latency)
            .wrapping_add(u32::from(part > 0.5))
            .wrapping_sub(u32::from(part < -0.5));
        (ts.wrapping_sub(offset).wrapping_sub(rd) as i32, offset)
    }

    /// Can a packet with this margin be played?
    fn media_fits(&self, lead: i32) -> bool {
        lead >= (GUARD + 2 + self.decode_len) as i32
            && lead + self.packet_len as i32 <= MAX_AHEAD as i32
    }

    /// Map `ts` on the media clock when there is one and the packet can be
    /// played in time, otherwise so that it plays `target` samples from now.
    fn resync(&mut self, reason: Resync, ts: u32, rd: u32, frac: f32, media: Option<&Media>) {
        let mut offset = 0u32;
        self.update_target();
        self.on_media = false;
        self.media_agree = false;
        if let Some(m) = media {
            let (lead, o) = self.media_offset(m, ts, rd, frac);
            self.media_lead = lead;
            offset = o;
            self.on_media = self.media_fits(lead);
        }
        if !self.on_media {
            offset = ts.wrapping_sub(rd.wrapping_add(self.target as u32));
        }
        let margin = ts.wrapping_sub(offset).wrapping_sub(rd) as i32 as f32;
        self.release_played(rd);

        // Only what has been written, or finalized: the rest is empty already
        let end = if self.filled.wrapping_sub(self.walk) as i32 > 0 { self.filled } else { self.walk };
        let mut pos = rd.wrapping_add(GUARD);
        while end.wrapping_sub(pos) as i32 > 0 {
            self.st.cell[(pos & MASK) as usize] = CELL_EMPTY;
            pos = pos.wrapping_add(1);
        }
        self.filled = rd;
        self.rewind_to(rd.wrapping_add(GUARD));

        self.ts_offset = offset;
        self.margin_f = margin;
        self.margin = margin;
        self.margin_lo = margin;
        self.margin_hi = margin;
        self.last_write = ts.wrapping_sub(offset);
        self.phase_f = match media {
            Some(m) if self.on_media => self.media_phase(m, rd, frac),
            _ => 0.0,
        };
        self.locked_for = 0;
        self.late_run = false;
        self.resync_req = Resync::None;
        self.resync_last = reason;
        if reason == Resync::Start {
            self.primed = false; // the initial silence is not concealment
        } else {
            self.stats.resyncs = self.stats.resyncs.wrapping_add(1);
        }
        // The integrator is kept on purpose: it holds the frequency offset of
        // the crystals, which a resync does not change.
    }

    /// Choose between the two clocks before a packet is placed. May request a resync.
    fn select_clock(&mut self, ts: u32, rd: u32, frac: f32, media: Option<&Media>) {
        self.media_seen = media.is_some();
        let Some(m) = media else {
            if self.on_media {
                // go on from here, without any jump
                self.on_media = false;
                self.target = self.margin_f;
            }
            self.media_agree = false;
            return;
        };
        if self.on_media {
            if fabsf(self.media_phase(m, rd, frac)) > MEDIA_ERR_MAX {
                self.resync_req = Resync::Media; // the time has been set
            }
            return;
        }
        let (lead, _) = self.media_offset(m, ts, rd, frac);
        self.media_lead = lead;
        if !self.media_fits(lead) {
            self.media_agree = false;
        } else if !self.media_agree {
            self.media_agree = true;
            self.media_since = rd;
        } else if rd.wrapping_sub(self.media_since) >= MEDIA_AGREE_S * self.fs_hz {
            let phase = self.media_phase(m, rd, frac);
            if fabsf(phase) > MEDIA_ERR_MAX {
                self.resync_req = Resync::Media;
            } else {
                self.on_media = true;
                self.phase_f = phase;
            }
        }
    }

    fn clock_recovery(&mut self, margin: f32, phase: Option<f32>, elapsed: u32) {
        let fs = self.fs_hz as f32;
        let dt = clampf(elapsed as f32 / fs, 0.0, 0.1);

        let d = fabsf(margin - self.margin);
        self.jitter += (d - self.jitter) * (1.0 / 16.0);
        self.margin = margin;
        self.margin_lo = fminf(self.margin_lo, margin);
        self.margin_hi = fmaxf(self.margin_hi, margin);

        self.margin_f += (margin - self.margin_f) * (dt / (FILTER_TAU_S + dt));
        if let Some(p) = phase {
            self.phase_f += (p - self.phase_f) * (dt / (FILTER_TAU_S + dt));
        }

        // The media clock is free of network jitter: the fast loop can stay
        let acq = self.locked_for < ACQ_TIME_S * self.fs_hz;
        let fast = acq || phase.is_some();
        let kp = if fast { KP_ACQ } else { KP_TRACK };
        let ki = if fast { KI_ACQ } else { KI_TRACK };
        if acq {
            self.locked_for = self.locked_for.wrapping_add(elapsed);
        }

        // Packets arriving earlier and earlier: the sender is faster than us.
        let err = if phase.is_some() { self.phase_f } else { self.margin_f - self.target };
        self.integ = clampf(self.integ + ki * err * dt, -PPM_MAX, PPM_MAX);
        self.ppm = clampf(kp * err + self.integ, -PPM_MAX, PPM_MAX);
    }

    /// Everything that depends on the arrival time of a packet of n samples:
    /// statistics, clock recovery, alignment. decode_len: time it may take to
    /// decode, in samples. Returns None if the packet is useless, else whether
    /// it came in order.
    pub fn arrival(
        &mut self,
        pkt: &rtp::Packet,
        n: u32,
        decode_len: u32,
        rd: u32,
        frac: f32,
        media: Option<&Media>,
    ) -> Option<bool> {
        if n == 0 || n > MAX_PACKET {
            self.stats.malformed = self.stats.malformed.wrapping_add(1);
            return None;
        }
        self.stats.packets = self.stats.packets.wrapping_add(1);
        if self.tone_inc != 0 {
            return None;
        }

        // Sequence tracking (statistics only, placement relies on timestamps)
        let mut in_order = true;
        if !self.active || pkt.ssrc != self.ssrc {
            self.resync_req = if self.active { Resync::Ssrc } else { Resync::Start };
            self.ssrc = pkt.ssrc;
            self.seq_next = pkt.seq.wrapping_add(1);
            self.jitter = 0.0;
        } else {
            let delta = pkt.seq.wrapping_sub(self.seq_next) as i16;
            if delta == 0
                && !self.on_media
                && (pkt.timestamp.wrapping_sub(self.ts_next) as i32) < 0
                && self.resync_req == Resync::None
            {
                // The sender moved its timestamps back
                self.resync_req = Resync::TsJump;
            }
            if delta >= 0 {
                self.stats.lost = self.stats.lost.wrapping_add(delta as u32);
                self.seq_next = pkt.seq.wrapping_add(1);
            } else {
                in_order = false;
                self.stats.reordered = self.stats.reordered.wrapping_add(1);
            }
        }
        self.active = true;
        self.last_rx = rd;
        self.payload_type = pkt.payload_type;
        if n != self.packet_len || decode_len != self.decode_len {
            self.packet_len = n;
            self.decode_len = decode_len;
            if self.resync_req == Resync::None {
                self.resync_req = Resync::User;
            }
        }

        self.select_clock(pkt.timestamp, rd, frac, media);
        if self.resync_req != Resync::None {
            // A margin out of range on the media clock: leave it for now
            let m = if self.resync_req == Resync::Level { None } else { media };
            self.resync(self.resync_req, pkt.timestamp, rd, frac, m);
        }

        let pos = pkt.timestamp.wrapping_sub(self.ts_offset);
        let ahead = pos.wrapping_sub(rd) as i32;

        if ahead + n as i32 > MAX_AHEAD as i32 || ahead < -(self.fs_hz as i32) {
            self.resync(Resync::TsJump, pkt.timestamp, rd, frac, media);
        } else if ahead + n as i32 <= GUARD as i32 {
            // Entirely late. After a network stall the end of the burst is
            // often on time again, so only a sustained lateness moves the
            // time base.
            self.stats.late = self.stats.late.wrapping_add(1);
            if !self.late_run {
                self.late_run = true;
                self.late_since = rd;
                return None;
            }
            if rd.wrapping_sub(self.late_since) < self.fs_hz * LATE_RESYNC_MS / 1000 {
                return None;
            }
            self.resync(Resync::Late, pkt.timestamp, rd, frac, media);
        }
        self.late_run = false;

        if in_order {
            self.ts_next = pkt.timestamp.wrapping_add(n);
            let pos = pkt.timestamp.wrapping_sub(self.ts_offset);
            let ahead = pos.wrapping_sub(rd) as i32;
            let phase = match media {
                Some(m) if self.on_media => Some(self.media_phase(m, rd, frac)),
                _ => None,
            };
            let elapsed = pos.wrapping_sub(self.last_write);
            self.clock_recovery(ahead as f32 - frac, phase, elapsed);
            self.last_write = pos;
            // On the media clock, the margin is what the network makes it
            let err_max = fmaxf(LEVEL_ERR_MAX, 0.5 * self.target);
            if (!self.on_media && fabsf(self.margin_f - self.target) > err_max)
                || self.margin_f < MARGIN_FLOOR + self.decode_len as f32
            {
                self.resync_req = Resync::Level; // applied on the next packet
            }
        }
        Some(in_order)
    }

    /// Samples come from one of the two sources: decoded ones, or an L16/L24 payload
    fn store(&mut self, ts: u32, src: Source, n: u32, kind_: u8, rd: u32) -> bool {
        let pos = ts.wrapping_sub(self.ts_offset);
        let ahead = pos.wrapping_sub(rd) as i32;
        if ahead + n as i32 <= GUARD as i32 || ahead + n as i32 > MAX_AHEAD as i32 {
            return false;
        }
        let mut i = if ahead < GUARD as i32 { (GUARD as i32 - ahead) as u32 } else { 0 };
        let first = pos.wrapping_add(i);
        let mut written = false;
        while i < n {
            let idx = (pos.wrapping_add(i) & MASK) as usize;
            let cell = self.st.cell[idx];
            if kind(cell) == CELL_REAL || kind(cell) == CELL_SYNTH {
                i += 1;
                continue; // duplicate
            }
            self.st.pcm[idx] = match src {
                Source::Payload(p) => rtp::sample(p, self.bytes as usize, i as usize),
                Source::Pcm(p) => p[i as usize],
            };
            self.st.cell[idx] = kind_;
            self.stats.samples = self.stats.samples.wrapping_add(u32::from(kind_ == CELL_REAL));
            written = true;
            i += 1;
        }
        if written {
            if pos.wrapping_add(n).wrapping_sub(self.filled) as i32 > 0 {
                self.filled = pos.wrapping_add(n);
            }
            self.rewind_to(first);
        }
        written
    }

    /// Store one L16 or L24 packet. rd as above, frac the elapsed part [0..1[
    /// of the current sample period. media: media clock at the same time.
    pub fn rx(&mut self, pkt: &rtp::Packet, rd: u32, frac: f32, media: Option<&Media>) {
        let len = pkt.payload.len() as u32;
        let n = if len.is_multiple_of(self.bytes) { len / self.bytes } else { 0 };
        let n_ok = if n <= MAX_LINEAR { n } else { 0 };
        let Some(in_order) = self.arrival(pkt, n_ok, 0, rd, frac, media) else {
            return;
        };
        if self.store(pkt.timestamp, Source::Payload(pkt.payload), n, CELL_REAL, rd) && !in_order {
            self.found();
        }
    }

    /// Store decoded samples of a packet accepted by arrival(); synthetic ones
    /// count as concealed. False if all of them were too late or already there.
    pub fn write(&mut self, ts: u32, pcm: &[i32], synthetic: bool, rd: u32) -> bool {
        self.active
            && self.tone_inc == 0
            && self.store(
                ts,
                Source::Pcm(pcm),
                pcm.len() as u32,
                if synthetic { CELL_SYNTH } else { CELL_REAL },
                rd,
            )
    }

    /// A packet counted as lost has been found: it was only reordered
    pub fn found(&mut self) {
        if self.stats.lost != 0 {
            self.stats.lost -= 1;
        }
    }

    /// Forget the stream: the next packet starts a new one
    pub fn stop(&mut self) {
        self.active = false;
    }

    /// Align the stream again on its next packet
    pub fn realign(&mut self) {
        if self.active {
            self.resync_req = Resync::User;
        }
    }

    /// Control tick, once per period after the reader: releases played cells
    /// and finalizes the ones the next period reads. True when the stream has
    /// just timed out.
    pub fn tick(&mut self, rd: u32) -> bool {
        let mut timed_out = false;

        self.release_played(rd);
        if (self.walk.wrapping_sub(rd.wrapping_add(GUARD)) as i32) < 0 {
            self.stats.underruns = self.stats.underruns.wrapping_add(1);
            self.walk = rd.wrapping_add(GUARD);
        }
        self.finalize(rd.wrapping_add(self.tick).wrapping_add(HORIZON_EXTRA));

        if (self.filled.wrapping_sub(rd) as i32) < 0 {
            self.filled = rd; // never too old to be compared
        }
        let timeout = (self.fs_hz * TIMEOUT_MS / 1000).max(TIMEOUT_PACKETS * self.packet_len);
        if self.active && rd.wrapping_sub(self.last_rx) > timeout {
            self.active = false;
            timed_out = true;
        }
        timed_out
    }

    pub fn set_latency(&mut self, latency: u32, margin_min: u32) {
        self.latency = latency.min(LATENCY_MAX);
        self.margin_min = margin_min.clamp(GUARD + 2, LATENCY_MAX / 2);
        self.realign();
    }

    pub fn set_out_delay(&mut self, samples: u32) {
        self.out_delay = samples;
        self.realign();
    }

    /// 0: off
    pub fn set_tone(&mut self, freq_hz: u32) {
        self.active = false;
        self.tone_phase = 0;
        self.tone_inc = ((u64::from(freq_hz) << 32) / u64::from(self.fs_hz)) as u32;
    }

    /// Copy the played samples from *pos up to rd (excluded)
    pub fn history(&self, rd: u32, pos: &mut u32, out: &mut [i32], concealed: &mut [bool]) -> usize {
        if rd.wrapping_sub(*pos) > HISTORY {
            *pos = rd.wrapping_sub(HISTORY);
        }
        let mut n = 0;
        while n < out.len() && n < concealed.len() && *pos != rd {
            out[n] = self.ring_get(*pos);
            let ramp = u32::from(self.st.cell[(*pos & MASK) as usize] >> 2);
            concealed[n] = ramp == RAMP || ramp == RAMP_SYNTH;
            n += 1;
            *pos = pos.wrapping_add(1);
        }
        n
    }

    pub fn snapshot(&mut self, reset_extrema: bool) -> Snapshot {
        let on_media = self.active && self.on_media;
        let s = Snapshot {
            stats: self.stats,
            active: self.active,
            tone: self.tone_inc != 0,
            resync_last: self.resync_last,
            ssrc: self.ssrc,
            payload_type: self.payload_type,
            packet_len: self.packet_len,
            decode_len: self.decode_len,
            latency_cfg: self.latency,
            margin_min: self.margin_min,
            latency: if on_media {
                self.latency as f32 + self.phase_f
            } else {
                self.margin_f + (self.packet_len + self.out_delay) as f32
            },
            target: self.target,
            margin_f: self.margin_f,
            margin_lo: self.margin_lo,
            margin_hi: self.margin_hi,
            jitter: self.jitter,
            ppm: self.ppm,
            on_media,
            media_seen: self.media_seen,
            media_lead: self.media_lead - self.decode_len as i32,
            phase: self.phase_f,
            tracking: self.active && self.locked_for >= ACQ_TIME_S * self.fs_hz,
        };
        if reset_extrema {
            self.margin_lo = self.margin;
            self.margin_hi = self.margin;
        }
        s
    }

    pub fn reset_stats(&mut self) {
        self.stats = Stats::default();
        self.margin_lo = self.margin;
        self.margin_hi = self.margin;
    }
}

#[derive(Clone, Copy)]
enum Source<'a> {
    Payload(&'a [u8]),
    Pcm(&'a [i32]),
}
