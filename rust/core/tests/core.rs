// SPDX-License-Identifier: MIT
//! Host tests of the Rust core: the same as `c/tests/test_core.c`, step by
//! step, with the same pseudo-random sequence. Each scenario prints the same
//! checksum of its outputs as the C test when both cores compute exactly the
//! same samples (`make compare` at the top of the repository).

use ons_core::asrc::Asrc;
use ons_core::engine::Engine;
use ons_core::jitter_buffer::{self as jb, JitterBuffer, Store};
use ons_core::matrix::Matrix;
use ons_core::rtp;
use std::f64::consts::PI;

const FS: f64 = 48000.0;
const PERIOD: usize = 4;
const MAXQ: usize = 8192;
const FNV_START: u32 = 2_166_136_261;

struct Rnd(u32);

impl Rnd {
    fn next(&mut self) -> f64 {
        self.0 ^= self.0 << 13;
        self.0 ^= self.0 >> 17;
        self.0 ^= self.0 << 5;
        f64::from(self.0) / 4_294_967_296.0
    }
}

fn fnv(mut h: u32, v: u32) -> u32 {
    for i in 0..4 {
        h ^= (v >> (8 * i)) & 0xFF;
        h = h.wrapping_mul(16_777_619);
    }
    h
}

/// Test signal of the sender: sine at `hz`, -6 dBFS, sample k of its clock
fn tone(hz: f64, k: u32) -> f64 {
    0.5 * (2.0 * PI * hz * f64::from(k) / FS).sin()
}

fn full_scale(x: f64) -> i32 {
    (x * 2_147_483_648.0).round_ties_even() as i64 as i32
}

#[test]
fn rtp_l16_l24() {
    let mut s = rtp::Stream { ssrc: 0x1122_3344, seq: 0xFFFF, payload_type: 97, bytes: 3 };
    let pcm = [i32::MAX, i32::MIN, 0x1234_56F8, -0x1234_56F8];
    let mut buf = [0u8; 64];
    let len = s.build(&mut buf, 0xCAFE_BABE, &pcm);
    assert_eq!(len, 24);
    assert_eq!(s.seq, 0);
    let p = rtp::parse(&buf[..len]).expect("parse");
    assert_eq!((p.ssrc, p.seq, p.timestamp, p.payload_type), (0x1122_3344, 0xFFFF, 0xCAFE_BABE, 97));
    assert_eq!(p.payload.len(), 12);
    assert_eq!(rtp::sample(p.payload, 3, 0), 0x7FFF_FF00);
    assert_eq!(rtp::sample(p.payload, 3, 1), i32::MIN);
    assert_eq!(rtp::sample(p.payload, 3, 2), 0x1234_5700);
    assert_eq!(rtp::sample(p.payload, 3, 3), -0x1234_5700);

    s.bytes = 2;
    let len = s.build(&mut buf, 1, &pcm);
    assert_eq!(len, 20);
    assert_eq!(rtp::sample(rtp::parse(&buf[..len]).unwrap().payload, 2, 2), 0x1234_0000);

    buf[0] = 0x40; // version 1
    assert!(rtp::parse(&buf[..len]).is_none());
    buf[0] = 0xA0; // padding of 0
    buf[len - 1] = 0;
    assert!(rtp::parse(&buf[..len]).is_none());
    assert!(rtp::parse(&buf[..11]).is_none());
}

#[test]
fn asrc() {
    let ring: Vec<i32> = (0..4096u32).map(|i| full_scale(tone(1000.0, i))).collect();
    for ppm in [0.0f32, 250.0, -250.0] {
        let mut a = Asrc::new(10);
        let mut out = [0.0f32; PERIOD];
        let (mut err, mut sig, mut x) = (0.0f64, 0.0f64, 11.0f64);
        for _ in (0..3000).step_by(PERIOD) {
            a.run(&ring, 4095, ppm, &mut out);
            for o in out {
                let ideal = 0.5 * (2.0 * PI * 1000.0 * x / FS).sin();
                err += (f64::from(o) - ideal).powi(2);
                sig += ideal * ideal;
                x += 1.0 + f64::from(ppm) * 1e-6;
            }
        }
        let snr = 10.0 * (sig / err).log10();
        println!("  {ppm:+6.1} ppm  1 kHz  SNR {snr:.1} dB");
        assert!(snr > 80.0, "SNR {snr:.1} dB");
    }
}

#[test]
fn matrix() {
    let mut m = Matrix::new(2, 3);
    let inp = [[1.0f32, 2.0, 3.0, 4.0], [10.0, 20.0, 30.0, 40.0]];
    let mut out = [[0.0f32; 4]; 3];
    m.set(0, 0, 1.0);
    m.set(1, 0, 0.5);
    m.set(1, 1, 0.1);
    m.run(&inp, &mut out, 4);
    assert_eq!(out[0][3], 4.0);
    assert!((out[1][2] - 4.5).abs() < 1e-6);
    assert_eq!(out[2][1], 0.0);
    m.set(1, 0, 0.0);
    m.run(&inp, &mut out, 4);
    assert!((out[1][3] - 4.0).abs() < 1e-6);
    assert_eq!(m.inputs_used(1), 1);
}

// --- received stream -------------------------------------------------------

struct Scenario {
    name: &'static str,
    packet: u32,
    ppm: f64,
    jitter_us: f64,
    loss: f64,
    reorder: f64,
    stall_at: f64,
    stall_ms: f64,
    restart_at: f64,
    seconds: f64,
    latency: u32,
    bytes: u32,
    clean: bool,
}

#[derive(Clone)]
struct Dgram {
    at: f64,
    len: usize,
    data: [u8; rtp::HEADER_LEN + 3 * jb::MAX_LINEAR as usize],
}

impl Dgram {
    fn new() -> Self {
        Dgram { at: 0.0, len: 0, data: [0; rtp::HEADER_LEN + 3 * jb::MAX_LINEAR as usize] }
    }
}

fn make_packet(d: &mut Dgram, s: &mut rtp::Stream, ts: u32, k: u32, n: u32) {
    let pcm: Vec<i32> = (0..n).map(|i| full_scale(tone(440.0, k + i))).collect();
    d.len = s.build(&mut d.data, ts, &pcm);
}

fn run(s: &Scenario) -> Vec<String> {
    let mut failures = Vec::new();
    let mut store = Box::new(Store::new());
    let mut q = vec![Dgram::new(); MAXQ];
    let (mut qh, mut qt) = (0usize, 0usize);
    let mut rnd = Rnd(1);

    let mut j = JitterBuffer::new(&mut store, FS as u32, PERIOD as u32, s.bytes);
    j.set_out_delay(1);
    j.set_latency(s.latency, PERIOD as u32);
    let mut a = Asrc::new(0);

    let mut tx = rtp::Stream { ssrc: 0x1234, seq: 65000, payload_type: 96, bytes: s.bytes as u8 };
    let ts0: u32 = 0xFFFF_F000; // crosses the 32-bit wrap
    let fs_tx = FS * (1.0 + s.ppm * 1e-6);
    let period = PERIOD as f64 / FS;
    let (mut t, mut sent_until, mut last_arrival, mut max_step, mut prev) = (0.0f64, 0.0, 0.0, 0.0, 0.0);
    let (mut ppm_lo, mut ppm_hi) = (1e9f64, -1e9f64);
    let (mut k, mut mid_concealed) = (0u32, 0u32);
    let (mut restarted, mut mid) = (false, false);
    let mut out = [0.0f32; PERIOD];
    let mut sum = FNV_START;

    while t < s.seconds {
        // packets produced up to the start of this period
        while sent_until <= t + period {
            let sent = f64::from(k + s.packet) / fs_tx;
            sent_until = sent;
            if s.restart_at > 0.0 && sent > s.restart_at && !restarted {
                restarted = true;
                tx.ssrc += 1;
                tx.seq = 7;
            }
            if rnd.next() >= s.loss {
                let i = qh % MAXQ;
                make_packet(&mut q[i], &mut tx, ts0.wrapping_add(k), k, s.packet);
                q[i].at = sent + rnd.next() * s.jitter_us * 1e-6;
                if s.stall_at > 0.0 && sent > s.stall_at && sent < s.stall_at + s.stall_ms * 1e-3 {
                    q[i].at = s.stall_at + s.stall_ms * 1e-3;
                }
                if q[i].at < last_arrival {
                    q[i].at = last_arrival; // FIFO network
                }
                last_arrival = q[i].at;
                qh += 1;
                if rnd.next() < s.reorder && qh - qt >= 2 {
                    // swap with the previous one, keeping the arrival times
                    let (pi, ci) = ((qh - 2) % MAXQ, (qh - 1) % MAXQ);
                    let (at_a, at_b) = (q[pi].at, q[ci].at);
                    q.swap(pi, ci);
                    q[pi].at = at_a;
                    q[ci].at = at_b;
                }
            } else {
                tx.seq = tx.seq.wrapping_add(1);
            }
            k += s.packet;
        }

        // the engine handles the packets arrived before the period starts
        while qt != qh && q[qt % MAXQ].at < t {
            let d = &q[qt % MAXQ];
            qt += 1;
            let p = rtp::parse(&d.data[..d.len]).expect("parse");
            j.rx(&p, a.rd(), 0.0, None);
        }

        let rd = a.run(j.ring(), jb::MASK, j.ppm(), &mut out);
        j.tick(rd);
        for o in out {
            sum = fnv(sum, o.to_bits());
            let step = (f64::from(o) - prev).abs();
            prev = f64::from(o);
            if mid && step > max_step {
                max_step = step;
            }
        }
        t += period;

        if !mid && t > s.seconds / 2.0 {
            mid = true;
            mid_concealed = j.stats().concealed;
        }
        if mid && t > s.seconds * 0.75 {
            ppm_lo = ppm_lo.min(f64::from(j.ppm()));
            ppm_hi = ppm_hi.max(f64::from(j.ppm()));
        }
    }

    let snap = j.snapshot(false);
    let st = &snap.stats;
    let late_concealed = st.concealed - mid_concealed;
    println!(
        "  {:<20} ppm {:+7.2} ({:+.2}..{:+.2}) latency {:5.1} margin {:5.1}/{:5.1} lost {} late {} \
         reord {} conceal {}/{} resync {}({}) step {:.4}",
        s.name, snap.ppm, ppm_lo, ppm_hi, snap.latency, snap.margin_f, snap.target, st.lost,
        st.late, st.reordered, st.concealed, late_concealed, st.resyncs, snap.resync_last.name(),
        max_step
    );
    println!("  {:<20} checksum {:08x}", s.name, fnv(sum, j.ppm().to_bits()));
    if st.underruns != 0 {
        failures.push(format!("{}: underruns {}", s.name, st.underruns));
    }
    if (f64::from(snap.ppm) - s.ppm).abs() >= 10.0 {
        failures.push(format!("{}: ppm {:.2}, sender {:.2}", s.name, snap.ppm, s.ppm));
    }
    if s.clean {
        if late_concealed != 0 {
            failures.push(format!("{}: concealed {late_concealed} in the second half", s.name));
        }
        if max_step >= 0.03 {
            failures.push(format!("{}: output step {max_step:.4}: glitch", s.name));
        }
    }
    failures
}

#[test]
fn jitter_buffer() {
    #[rustfmt::skip]
    let scenarios = [
        Scenario { name: "clean L24 250us", packet: 12, ppm: 0.0, jitter_us: 0.0, loss: 0.0, reorder: 0.0, stall_at: 0.0, stall_ms: 0.0, restart_at: 0.0, seconds: 20.0, latency: 48, bytes: 3, clean: true },
        Scenario { name: "+100 ppm, 200us", packet: 12, ppm: 100.0, jitter_us: 200.0, loss: 0.0, reorder: 0.0, stall_at: 0.0, stall_ms: 0.0, restart_at: 0.0, seconds: 30.0, latency: 48, bytes: 3, clean: true },
        Scenario { name: "-150 ppm, 500us", packet: 12, ppm: -150.0, jitter_us: 500.0, loss: 0.0, reorder: 0.0, stall_at: 0.0, stall_ms: 0.0, restart_at: 0.0, seconds: 30.0, latency: 96, bytes: 3, clean: true },
        Scenario { name: "L16 1ms, +50 ppm", packet: 48, ppm: 50.0, jitter_us: 300.0, loss: 0.0, reorder: 0.0, stall_at: 0.0, stall_ms: 0.0, restart_at: 0.0, seconds: 30.0, latency: 96, bytes: 2, clean: true },
        Scenario { name: "loss 1%", packet: 12, ppm: 30.0, jitter_us: 200.0, loss: 0.01, reorder: 0.0, stall_at: 0.0, stall_ms: 0.0, restart_at: 0.0, seconds: 20.0, latency: 48, bytes: 3, clean: false },
        Scenario { name: "reorder 2%", packet: 12, ppm: -30.0, jitter_us: 200.0, loss: 0.0, reorder: 0.02, stall_at: 0.0, stall_ms: 0.0, restart_at: 0.0, seconds: 20.0, latency: 96, bytes: 3, clean: true },
        Scenario { name: "stall 20 ms", packet: 12, ppm: 20.0, jitter_us: 200.0, loss: 0.0, reorder: 0.0, stall_at: 5.0, stall_ms: 20.0, restart_at: 0.0, seconds: 20.0, latency: 48, bytes: 3, clean: false },
        Scenario { name: "sender restart", packet: 12, ppm: 40.0, jitter_us: 200.0, loss: 0.0, reorder: 0.0, stall_at: 0.0, stall_ms: 0.0, restart_at: 6.0, seconds: 20.0, latency: 48, bytes: 3, clean: true },
    ];
    let failures: Vec<String> = scenarios.iter().flat_map(run).collect();
    assert!(failures.is_empty(), "{failures:#?}");
}

// --- engine ----------------------------------------------------------------

/// Capture channel 0: a ramp that tells the sample index
fn ramp(n: u32) -> i32 {
    ((n & 0xFFFF) << 12) as i32
}

#[test]
fn engine() {
    let hw = 8usize;
    let mut store = Box::new(Store::new());
    let mut e = Box::new(Engine::new(FS as u32, PERIOD, hw).expect("init"));
    e.rx_open(0, &mut store, 3, 48, 16).expect("rx open");
    e.tx_open(0, 0xABCD, 97, 3, 12, 1000).expect("tx open");
    e.matrix.set(0, hw, 1.0); // received stream 0 -> playback 0
    e.matrix.set(hw, 0, 1.0); // capture 0 -> sent stream 0

    let mut s = rtp::Stream { ssrc: 0x55, seq: 0, payload_type: 97, bytes: 3 };
    let mut capture = [0i32; PERIOD * 8];
    let mut playback = [0i32; PERIOD * 8];
    let mut d = Dgram::new();
    let (mut peak, mut k) = (0.0f64, 0u32);
    let mut history = vec![0.0f32; 48000];
    let mut sum = FNV_START;
    let (mut sent_sum, mut packets, mut ts_next, mut sample, mut mismatches) =
        (FNV_START, 0u32, 0u32, 0u32, 0u32);

    for period in 0..(48000 / PERIOD) as u32 {
        // a 250 us packet every 3 periods, same clock as ours
        if period % 3 == 0 {
            make_packet(&mut d, &mut s, 5000 + k, k, 12);
            e.receive(0, &d.data[..d.len]);
            k += 12;
        }
        for f in 0..PERIOD {
            for c in 0..hw {
                capture[f * hw + c] = if c == 0 { ramp(period * PERIOD as u32 + f as u32) } else { 0 };
            }
        }
        e.process(&capture, &mut playback, |tx, packet| {
            for b in packet {
                sent_sum = fnv(sent_sum, u32::from(*b));
            }
            let Some(p) = rtp::parse(packet).filter(|_| tx == 0) else {
                mismatches += 1;
                return;
            };
            if packets != 0 && p.timestamp != ts_next {
                mismatches += 1;
            }
            let n = p.payload.len() / 3;
            for i in 0..n {
                if rtp::sample(p.payload, 3, i) != ramp(sample) {
                    mismatches += 1;
                }
                sample += 1;
            }
            ts_next = p.timestamp.wrapping_add(n as u32);
            packets += 1;
        });
        for f in 0..PERIOD {
            let n = period as usize * PERIOD + f;
            sum = fnv(sum, playback[f * hw] as u32);
            let v = f64::from(playback[f * hw]) / 2_147_483_648.0;
            history[n] = v as f32;
            peak = peak.max(v.abs());
        }
    }
    // delay of the received stream: playback n = sender sample n - lag
    let err_at = |l: u32| -> f64 {
        (40000..48000u32)
            .map(|n| (f64::from(history[n as usize]) - tone(440.0, n - l)).powi(2))
            .sum()
    };
    let lag = (0..200u32).min_by(|a, b| err_at(*a).total_cmp(&err_at(*b))).unwrap();
    let sig: f64 = (40000..48000u32).map(|n| tone(440.0, n - lag).powi(2)).sum();
    let snr = 10.0 * (sig / err_at(lag)).log10();
    let snap = e.rx(0).unwrap().jb.snapshot(false);
    println!(
        "  playback: peak {peak:.3}, lag {lag} samples, SNR {snr:.1} dB, ppm {:+.2}; \
         sent: {packets} packets, {mismatches} mismatches",
        snap.ppm
    );
    println!("  engine               checksum {sum:08x} {sent_sum:08x}");
    assert!((peak - 0.5).abs() < 0.01, "peak {peak:.3}");
    assert!(snr > 60.0, "SNR");
    assert_eq!(packets, 48000 / 12);
    assert_eq!(mismatches, 0);
}
