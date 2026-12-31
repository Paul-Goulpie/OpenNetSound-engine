// SPDX-License-Identifier: MIT
//! ons-engine-rs: Linux platform layer of the Rust prototype
//! (docs/prototype.md), the same as `c/linux/main.c`: same threads, same
//! system calls, same options and same report.
//!
//! Audio thread (the main thread): SCHED_FIFO on the isolated CPU, ALSA hw
//! device, playback and capture linked and never stopped: one blocking read
//! and one write per period. At the start of each period it hands the received
//! packets to the core, runs it and queues the packets to send.
//!
//! Network thread: lower real-time priority on another CPU. One UDP socket per
//! received stream (port base + i), datagrams into a lock-free queue; packets
//! to send from another queue, to the destination port base + i.

mod pcm;

use ons_core::engine::{self, Engine};
use ons_core::jitter_buffer::Store;
use ons_core::spsc::{Consumer, MTU, Producer, Spsc};
use pcm::Pcm;
use std::io::ErrorKind;
use std::net::{Ipv4Addr, UdpSocket};
use std::os::fd::AsRawFd;
use std::process::exit;
use std::sync::atomic::{AtomicBool, AtomicU64, Ordering::Relaxed};
use std::{mem, ptr, thread};

const START_PERIODS: u64 = 1000; // not measured: the streams settle
const HIST_US: usize = 1000; // histograms in µs, last bucket: beyond
const SEND_BATCH: usize = 64; // packets per sendmmsg()

#[derive(Clone)]
struct Options {
    device: String,
    rate: u32,
    channels: u32,
    period: u32,
    periods: u32,
    seconds: u64,
    audio_cpu: i32,
    audio_prio: i32,
    net_cpu: i32,
    net_prio: i32,
    rx: u32,
    tx: u32,
    packet: u32,
    latency: u32,
    bytes: u32,
    port: u16,
    dest_port: u16,
    dest: Ipv4Addr,
    full: bool,
}

static STOP: AtomicBool = AtomicBool::new(false);
static RX_DROPPED: AtomicU64 = AtomicU64::new(0);
static TX_SENT: AtomicU64 = AtomicU64::new(0);
static TX_ERRORS: AtomicU64 = AtomicU64::new(0);

const USAGE: &str = "usage: ons-engine-rs [options]
  -D DEVICE    ALSA device (default hw:0,0)
  -r RATE      sample rate (default 48000)
  -c CHANNELS  channels of the device (default 8)
  -p FRAMES    period size (default 4)
  -n PERIODS   periods in the buffer (default 4)
  -t SECONDS   duration, 0 until a signal (default 60)
  -a CPU       CPU of the audio thread (default 1)
  -P PRIORITY  SCHED_FIFO priority of the audio thread (default 80)
  -A CPU       CPU of the network thread (default 0)
  -Q PRIORITY  SCHED_FIFO priority of the network thread, below the
               interrupt threads of the network driver (default 40)
  -i STREAMS   received streams, UDP ports PORT.. (default 8)
  -o STREAMS   sent streams, to HOST ports DPORT.. (default 8)
  -u PORT      first port of the received streams (default 5004)
  -d HOST      destination of the sent streams (IPv4, default 127.0.0.1)
  -U DPORT     first destination port (default 6004)
  -k SAMPLES   samples per sent packet (default 12, 250 us)
  -l SAMPLES   latency of the received streams (default 96, 2 ms)
  -b BYTES     2: L16, 3: L24 (default 3)
  -m           diagonal matrix: received i -> sent i and playback i,
               capture i -> sent i (default: full matrix)
";

fn usage_error() -> ! {
    eprint!("{USAGE}");
    exit(2)
}

fn parse_options() -> Options {
    let mut o = Options {
        device: "hw:0,0".into(),
        rate: 48000,
        channels: 8,
        period: 4,
        periods: 4,
        seconds: 60,
        audio_cpu: 1,
        audio_prio: 80,
        net_cpu: 0,
        net_prio: 40,
        rx: 8,
        tx: 8,
        packet: 12,
        latency: 96,
        bytes: 3,
        port: 5004,
        dest_port: 6004,
        dest: Ipv4Addr::LOCALHOST,
        full: true,
    };
    let mut args = std::env::args().skip(1);
    while let Some(a) = args.next() {
        let flag = a.strip_prefix('-').filter(|f| !f.is_empty()).unwrap_or_else(|| usage_error());
        let (c, rest) = flag.split_at(1);
        match c {
            "m" => {
                o.full = false;
                continue;
            }
            "h" => {
                print!("{USAGE}");
                exit(0)
            }
            _ => {}
        }
        let v = if rest.is_empty() { args.next().unwrap_or_else(|| usage_error()) } else { rest.into() };
        fn num<T: std::str::FromStr>(v: &str) -> T {
            v.parse().unwrap_or_else(|_| usage_error())
        }
        match c {
            "D" => o.device = v,
            "r" => o.rate = num(&v),
            "c" => o.channels = num(&v),
            "p" => o.period = num(&v),
            "n" => o.periods = num(&v),
            "t" => o.seconds = num(&v),
            "a" => o.audio_cpu = num(&v),
            "P" => o.audio_prio = num(&v),
            "A" => o.net_cpu = num(&v),
            "Q" => o.net_prio = num(&v),
            "i" => o.rx = num(&v),
            "o" => o.tx = num(&v),
            "u" => o.port = num(&v),
            "d" => {
                o.dest = v.parse().unwrap_or_else(|_| {
                    eprintln!("ons-engine-rs: bad address {v}");
                    exit(2)
                })
            }
            "U" => o.dest_port = num(&v),
            "k" => o.packet = num(&v),
            "l" => o.latency = num(&v),
            "b" => o.bytes = num(&v),
            _ => usage_error(),
        }
    }
    o
}

fn now_ns(clock: libc::clockid_t) -> u64 {
    let mut t = libc::timespec { tv_sec: 0, tv_nsec: 0 };
    // SAFETY: valid output pointer
    unsafe { libc::clock_gettime(clock, &mut t) };
    t.tv_sec as u64 * 1_000_000_000 + t.tv_nsec as u64
}

struct Hist {
    n: u64,
    sum_ns: u64,
    max_ns: u64,
    count: [u64; HIST_US + 1],
}

impl Hist {
    fn new() -> Self {
        Hist { n: 0, sum_ns: 0, max_ns: 0, count: [0; HIST_US + 1] }
    }

    fn add(&mut self, ns: u64) {
        let us = (ns / 1000) as usize;
        self.count[us.min(HIST_US)] += 1;
        self.n += 1;
        self.sum_ns += ns;
        self.max_ns = self.max_ns.max(ns);
    }

    /// Value under which a fraction q of the samples is, in µs
    fn quantile(&self, q: f64) -> usize {
        let rank = (q * self.n as f64) as u64;
        let mut seen = 0;
        for (i, c) in self.count[..HIST_US].iter().enumerate() {
            seen += c;
            if seen > rank {
                return i + 1;
            }
        }
        HIST_US
    }

    fn print(&self, name: &str) {
        if self.n == 0 {
            return;
        }
        println!(
            "{name:<10} mean {:.1} us, 50% < {} us, 99% < {} us, 99.9% < {} us, \
             99.99% < {} us, max {:.1} us, beyond {HIST_US} us: {}",
            self.sum_ns as f64 / 1000.0 / self.n as f64,
            self.quantile(0.5),
            self.quantile(0.99),
            self.quantile(0.999),
            self.quantile(0.9999),
            self.max_ns as f64 / 1000.0,
            self.count[HIST_US]
        );
    }
}

extern "C" fn on_signal(_: libc::c_int) {
    STOP.store(true, Relaxed);
}

fn realtime(cpu: i32, prio: i32, who: &str) {
    // SAFETY: plain system calls on the calling thread
    unsafe {
        if cpu >= 0 {
            let mut set: libc::cpu_set_t = mem::zeroed();
            libc::CPU_SET(cpu as usize, &mut set);
            if libc::sched_setaffinity(0, mem::size_of_val(&set), &set) != 0 {
                eprintln!("ons-engine-rs: {who}: CPU affinity failed");
            }
        }
        if prio > 0 {
            let p = libc::sched_param { sched_priority: prio };
            if libc::pthread_setschedparam(libc::pthread_self(), libc::SCHED_FIFO, &p) != 0 {
                eprintln!("ons-engine-rs: {who}: SCHED_FIFO failed");
            }
        }
    }
}

// --- network thread ---------------------------------------------------------

struct Net {
    epoll: i32,
    wake_fd: i32,
    tx_sock: UdpSocket,
    rx_sock: Vec<UdpSocket>,
    dest: Vec<libc::sockaddr_in>,
}

impl Net {
    fn open(o: &Options) -> std::io::Result<Net> {
        // SAFETY: plain system calls, results checked
        let (epoll, wake_fd) = unsafe { (libc::epoll_create1(0), libc::eventfd(0, libc::EFD_NONBLOCK)) };
        if epoll < 0 || wake_fd < 0 {
            return Err(std::io::Error::last_os_error());
        }
        let add = |fd: i32, id: u64| {
            let mut ev = libc::epoll_event { events: libc::EPOLLIN as u32, u64: id };
            // SAFETY: valid descriptors and event
            if unsafe { libc::epoll_ctl(epoll, libc::EPOLL_CTL_ADD, fd, &mut ev) } != 0 {
                return Err(std::io::Error::last_os_error());
            }
            Ok(())
        };
        add(wake_fd, engine::MAX_RX as u64)?;
        let mut rx_sock = Vec::new();
        for i in 0..o.rx as u16 {
            let port = o.port + i;
            let s = UdpSocket::bind((Ipv4Addr::UNSPECIFIED, port)).map_err(|e| {
                eprintln!("ons-engine-rs: UDP port {port}: {e}");
                e
            })?;
            s.set_nonblocking(true)?;
            add(s.as_raw_fd(), u64::from(i))?;
            rx_sock.push(s);
        }
        let dest = (0..o.tx as u16)
            .map(|i| libc::sockaddr_in {
                sin_family: libc::AF_INET as libc::sa_family_t,
                sin_port: (o.dest_port + i).to_be(),
                sin_addr: libc::in_addr { s_addr: u32::from(o.dest).to_be() },
                sin_zero: [0; 8],
            })
            .collect();
        Ok(Net { epoll, wake_fd, tx_sock: UdpSocket::bind((Ipv4Addr::UNSPECIFIED, 0))?, rx_sock, dest })
    }

    /// All the queued packets, in as few system calls as possible
    fn send_pending(&self, txq: &mut Consumer) {
        // SAFETY: plain data, all fields set below before use
        let mut msg: [libc::mmsghdr; SEND_BATCH] = unsafe { mem::zeroed() };
        let mut iov = [libc::iovec { iov_base: ptr::null_mut(), iov_len: 0 }; SEND_BATCH];
        loop {
            let count = (txq.available() as usize).min(SEND_BATCH);
            if count == 0 {
                return;
            }
            for k in 0..count {
                let s = txq.at(k as u32);
                iov[k] = libc::iovec { iov_base: s.data.as_ptr() as *mut _, iov_len: usize::from(s.len) };
                msg[k].msg_hdr.msg_name = (&raw const self.dest[usize::from(s.stream)]) as *mut _;
                msg[k].msg_hdr.msg_namelen = mem::size_of::<libc::sockaddr_in>() as u32;
                msg[k].msg_hdr.msg_iov = &raw mut iov[k];
                msg[k].msg_hdr.msg_iovlen = 1;
            }
            // SAFETY: the messages point to the queued slots, not released
            // before the call returns, and to the destination addresses
            let done = unsafe { libc::sendmmsg(self.tx_sock.as_raw_fd(), msg.as_mut_ptr(), count as u32, 0) };
            let done = done.max(0) as u64;
            TX_SENT.fetch_add(done, Relaxed);
            TX_ERRORS.fetch_add(count as u64 - done, Relaxed);
            txq.release_n(count as u32);
        }
    }

    fn receive(sock: &UdpSocket, stream: u16, rxq: &mut Producer) {
        let mut drop = [0u8; MTU];
        loop {
            match rxq.reserve() {
                None => {
                    if sock.recv(&mut drop).is_err() {
                        return;
                    }
                    RX_DROPPED.fetch_add(1, Relaxed);
                }
                Some(s) => match sock.recv(&mut s.data) {
                    Ok(len) => {
                        s.len = len as u16;
                        s.stream = stream;
                        rxq.commit();
                    }
                    Err(e) if e.kind() == ErrorKind::WouldBlock => return,
                    Err(_) => return,
                },
            }
        }
    }

    fn run(self, o: Options, mut rxq: Producer, mut txq: Consumer) {
        realtime(o.net_cpu, o.net_prio, "network thread");
        let mut ev = [libc::epoll_event { events: 0, u64: 0 }; engine::MAX_RX + 1];
        while !STOP.load(Relaxed) {
            // SAFETY: valid epoll descriptor and event array
            let n = unsafe { libc::epoll_wait(self.epoll, ev.as_mut_ptr(), ev.len() as i32, 100) };
            for e in &ev[..n.max(0) as usize] {
                let id = e.u64 as usize;
                if id == engine::MAX_RX {
                    let mut v = 0u64;
                    // SAFETY: 8 byte read of an eventfd
                    unsafe { libc::read(self.wake_fd, (&raw mut v).cast(), 8) };
                } else {
                    Net::receive(&self.rx_sock[id], id as u16, &mut rxq);
                }
            }
            self.send_pending(&mut txq);
        }
    }
}

// --- audio thread -----------------------------------------------------------

fn fail(what: &str, e: pcm::Error) -> ! {
    eprintln!("ons-engine-rs: {what}: {e}");
    exit(1)
}

fn start(play: &Pcm, capt: &Pcm, o: &Options, silence: &[i32]) -> pcm::Result<()> {
    play.drop_frames();
    capt.drop_frames();
    capt.unlink();
    play.prepare()?;
    capt.prepare()?;
    for _ in 0..o.periods {
        play.writei(silence)?;
    }
    capt.link(play)?;
    capt.start()
}

/// Before each playback write: late when the playback DMA has played all that
/// was written. Skip the periods it played without data, in the playback and
/// as many in the capture to keep the latency. Returns the periods lost.
fn catch_up(play: &Pcm, capt: &Pcm, o: &Options, inp: &mut [i32]) -> pcm::Result<u64> {
    let period = o.period as usize;
    let buffer = period * o.periods as usize;
    let avail = play.avail_update()?;
    if avail < buffer {
        return Ok(0);
    }
    let skip = ((avail - buffer) / period + 1) * period;
    if play.forward(skip)? != skip {
        return Err(pcm::Error(-libc::EIO));
    }
    for _ in (0..skip).step_by(period) {
        if capt.readi(inp)? != period {
            return Err(pcm::Error(-libc::EIO));
        }
    }
    Ok((skip / period) as u64)
}

fn configure(e: &mut Engine<'static>, o: &Options) {
    let stores: &'static mut [Store] =
        Box::leak((0..o.rx).map(|_| Store::new()).collect::<Vec<_>>().into_boxed_slice());
    for (i, store) in stores.iter_mut().enumerate() {
        e.rx_open(i, store, o.bytes, o.latency, o.period * o.periods).unwrap_or_else(|_| usage_error());
    }
    for i in 0..o.tx as usize {
        e.tx_open(i, 0x4F4E_5300 + i as u32, 96, o.bytes, o.packet as usize, 0x1000_0000u32.wrapping_mul(i as u32))
            .unwrap_or_else(|_| usage_error());
    }
    let (hw, rx, tx) = (o.channels as usize, o.rx as usize, o.tx as usize);
    let n_in = hw + rx;
    for out in 0..hw + tx {
        if o.full {
            for i in 0..n_in {
                e.matrix.set(out, i, 1.0 / n_in as f32);
            }
        } else if out < hw {
            if out < rx {
                e.matrix.set(out, hw + out, 1.0);
            }
        } else {
            let t = out - hw;
            if t < rx {
                e.matrix.set(out, hw + t, 0.5);
            }
            if t < hw {
                e.matrix.set(out, t, 0.5);
            }
        }
    }
}

fn main() {
    let o = parse_options();
    if o.rx as usize > engine::MAX_RX || o.tx as usize > engine::MAX_TX || o.periods == 0 {
        usage_error();
    }
    let mut e = Box::new(Engine::new(o.rate, o.period as usize, o.channels as usize).unwrap_or_else(|_| usage_error()));
    configure(&mut e, &o);

    let (rx_push, mut rx_pop) = Box::leak(Box::new(Spsc::new())).split();
    let (mut tx_push, tx_pop) = Box::leak(Box::new(Spsc::new())).split();
    let net = Net::open(&o).unwrap_or_else(|err| {
        eprintln!("ons-engine-rs: network: {err}");
        exit(1)
    });
    let wake_fd = net.wake_fd;
    // SAFETY: async-signal-safe handler, it only stores an atomic
    unsafe {
        libc::signal(libc::SIGINT, on_signal as *const () as libc::sighandler_t);
        libc::signal(libc::SIGTERM, on_signal as *const () as libc::sighandler_t);
        if libc::mlockall(libc::MCL_CURRENT | libc::MCL_FUTURE) != 0 {
            eprintln!("ons-engine-rs: mlockall: {}", std::io::Error::last_os_error());
        }
    }
    let net_thread = {
        let o = o.clone();
        thread::spawn(move || net.run(o, rx_push, tx_pop))
    };
    realtime(o.audio_cpu, o.audio_prio, "audio thread");

    let config = pcm::Config {
        rate: o.rate,
        channels: o.channels,
        period: o.period as usize,
        periods: o.periods as usize,
    };
    let mut play = Pcm::open(&o.device, false).unwrap_or_else(|err| fail("playback", err));
    let mut capt = Pcm::open(&o.device, true).unwrap_or_else(|err| fail("capture", err));
    play.setup(&config).unwrap_or_else(|err| fail("playback setup", err));
    capt.setup(&config).unwrap_or_else(|err| fail("capture setup", err));
    let samples = (o.period * o.channels) as usize;
    let mut inp = vec![0i32; samples];
    let mut out = vec![0i32; samples];
    let silence = vec![0i32; samples];

    let mut process = Box::new(Hist::new());
    let mut wakeup = Box::new(Hist::new());
    let (mut periods, mut late_events, mut late_periods, mut xruns, mut start_late) = (0u64, 0u64, 0u64, 0u64, 0u64);
    let (mut received, mut prev_wake, mut tx_full) = (0u64, 0u64, 0u64);
    let period_ns = u64::from(o.period) * 1_000_000_000 / u64::from(o.rate);
    let period = o.period as usize;

    start(&play, &capt, &o, &silence).unwrap_or_else(|err| fail("start", err));
    let t_start = now_ns(libc::CLOCK_MONOTONIC);
    let cpu_start = now_ns(libc::CLOCK_THREAD_CPUTIME_ID);
    let deadline_ns = if o.seconds != 0 { t_start + o.seconds * 1_000_000_000 } else { 0 };

    while !STOP.load(Relaxed) {
        let n = capt.readi(&mut inp);
        let wake = now_ns(libc::CLOCK_MONOTONIC);
        match n {
            Ok(n) if n == period => {}
            Ok(_) => fail("capture", pcm::Error(-libc::EIO)),
            Err(err) if err.0 == -libc::EPIPE || err.0 == -libc::ESTRPIPE => {
                xruns += 1;
                start(&play, &capt, &o, &silence).unwrap_or_else(|err| fail("restart", err));
                prev_wake = 0;
                continue;
            }
            Err(err) => fail("capture", err),
        }
        if periods >= START_PERIODS && prev_wake != 0 {
            wakeup.add((wake - prev_wake).abs_diff(period_ns));
        }
        prev_wake = wake;

        let lost = catch_up(&play, &capt, &o, &mut inp).unwrap_or_else(|err| fail("catch up", err));
        if lost != 0 && periods < START_PERIODS {
            start_late += 1;
            prev_wake = 0;
        } else if lost != 0 {
            late_events += 1;
            late_periods += lost;
            prev_wake = 0;
        }

        let core = now_ns(libc::CLOCK_MONOTONIC);
        while let Some(s) = rx_pop.peek() {
            e.receive(usize::from(s.stream), s.bytes());
            rx_pop.release();
            received += 1;
        }
        let mut queued = false;
        e.process(&inp, &mut out, |tx, packet| match tx_push.reserve() {
            None => tx_full += 1,
            Some(s) => {
                s.data[..packet.len()].copy_from_slice(packet);
                s.len = packet.len() as u16;
                s.stream = tx as u16;
                tx_push.commit();
                queued = true;
            }
        });
        if queued {
            let one = 1u64;
            // SAFETY: 8 byte write to an eventfd
            if unsafe { libc::write(wake_fd, (&raw const one).cast(), 8) } < 0 {
                tx_full += 1;
            }
        }
        if periods >= START_PERIODS {
            process.add(now_ns(libc::CLOCK_MONOTONIC) - core);
        }

        match play.writei(&out) {
            Ok(n) if n == period => {}
            Ok(_) => fail("playback", pcm::Error(-libc::EIO)),
            Err(err) => fail("playback", err),
        }
        periods += 1;
        if deadline_ns != 0 && wake >= deadline_ns {
            break;
        }
    }
    let t_end = now_ns(libc::CLOCK_MONOTONIC);
    let cpu_end = now_ns(libc::CLOCK_THREAD_CPUTIME_ID);
    STOP.store(true, Relaxed);
    net_thread.join().ok();
    play.drop_frames();
    capt.drop_frames();

    println!(
        "ons-engine-rs: {} Hz, {} channels, period {} x {}, {} received and {} sent streams, {} matrix",
        o.rate,
        o.channels,
        o.period,
        o.periods,
        o.rx,
        o.tx,
        if o.full { "full" } else { "diagonal" }
    );
    println!(
        "periods    {periods} in {:.1} s, late {late_events} times, {late_periods} periods lost, {xruns} xruns; \
         late at the start {start_late}",
        (t_end - t_start) as f64 / 1e9
    );
    println!("cpu        audio thread {:.1} %", 100.0 * (cpu_end - cpu_start) as f64 / (t_end - t_start) as f64);
    process.print("process");
    wakeup.print("wakeup");
    println!(
        "network    received {received}, dropped {}; sent {}, errors {}, queue full {tx_full}",
        RX_DROPPED.load(Relaxed),
        TX_SENT.load(Relaxed),
        TX_ERRORS.load(Relaxed)
    );
    for i in 0..o.rx as usize {
        let snap = e.rx(i).expect("open").jb.snapshot(false);
        let st = &snap.stats;
        println!(
            "rx {i:<2}      ppm {:+7.2} latency {:5.1} lost {} late {} reordered {} \
             concealed {} underruns {} resyncs {} ({})",
            snap.ppm,
            snap.latency,
            st.lost,
            st.late,
            st.reordered,
            st.concealed,
            st.underruns,
            st.resyncs,
            snap.resync_last.name()
        );
    }
    exit(if late_events != 0 || xruns != 0 { 1 } else { 0 })
}
