# Prototype: C or Rust

*[Version française](prototype-fr.md)*

ADR-0002 leaves the language of the audio engine open, C (C11) or Rust, to be chosen on a
prototype. The criterion is the **measured real-time behaviour** on the board: xruns under
load with periods of 4 frames × 4, time spent on the isolated CPU 1, and jitter of the
audio loop.

## Method

The same real-time core is written in both languages, without any OS dependency (C11
freestanding, Rust `no_std`), so that it stays portable to the Cortex-M4 (ADR-0006):

| Module | Role |
|--------|------|
| `rtp` | RTP parsing and building, L16 and L24, mono streams (ADR-0004) |
| `jitter_buffer` | jitter buffer and clock recovery: drift of the sender in ppm |
| `asrc` | resampler of each received stream, cubic (Catmull-Rom), driven by the drift (ADR-0003) |
| `matrix` | gain matrix: inputs = capture channels + received streams, outputs = playback channels + sent streams (ADR-0011) |
| `spsc` | lock-free queue of datagrams between the network thread and the audio thread |
| `engine` | one period: capture, received streams, matrix, playback, sent streams |

The jitter buffer and the RTP parser come from the STM32 projects of the same author;
the C version is the reference, the Rust one is a translation, checked with the same
tests.

Each language then gets its platform layer, written the same way:

- audio thread, `SCHED_FIFO`, on CPU 1 (isolated): ALSA `hw`, 4 frames × 4, streams that
  never stop (as `ons-latency -k`), one blocking read and one write per period; at the
  start of a period it takes the received packets from the queue, runs the core, and
  queues the packets to send;
- network thread, real-time priority below the audio one, on CPU 0: UDP sockets,
  reception into the queue, sending from the queue.

## Measurements

On the board, with the image tuning (PREEMPT_RT, CPU 1 isolated, audio interrupts on
CPU 0), for each language:

- load of the core: 8 received streams and 8 sent streams, L24, 1 ms packets (250 µs
  packets were planned: see step 3), full 16 × 16 matrix; streams from a computer (its
  own clock: the drift recovery works) and back to it;
- periods of 4 frames × 4 (the choice of ADR-0002) and 16 × 2 (4 times fewer ALSA calls);
- 10 min at rest and 10 min under NAND writes, like the measurements of ADR-0002;
- results: xruns and lost periods, CPU 1 time (total and per period, distribution of the
  processing time), wakeup jitter of the audio thread, size of the binary.

## Steps

1. Real-time core in C and its host tests (done).
2. The same core in Rust, the same tests (done).
3. Platform layers (ALSA, sockets, threads) in both languages, Yocto recipes, a stream
   generator on the computer (done).
4. Measurements on the board, choice, decision in ADR-0002.

## Results

### Step 1: C core, host tests

- resampler: SNR 154 dB at 0 ppm, 92 dB at ±250 ppm (1 kHz sine);
- received stream (simulation: sender with its own clock, network jitter, loss,
  reordering, stalls, restart of the sender): drift found within a few ppm, no underrun,
  no glitch once locked, latency held on its target (1 or 2 ms);
- engine: received stream played with an SNR of 140 dB, 4000 packets sent from the capture
  without any difference;
- Cortex-M4 build (`arm-none-eabi-gcc`, single precision FPU): about 6 KiB of code.

### Step 2: Rust core

- crate `ons-core`, `no_std`, no allocation, no `unsafe` but in the lock-free queue; the
  only dependency is `libm` (single precision math without the standard library);
- the same tests, with the same pseudo-random sequence: both cores give **exactly the same
  samples** in every scenario and in the engine test (`make compare`: same checksums of the
  outputs), so the measurements on the board compare the languages, not two algorithms;
- Cortex-M4 build (`thumbv7em-none-eabihf`): about 8 KiB of code, against 6 KiB for C
  (`libm` included).

### Step 3: platform layers, first runs on the board

- `ons-engine-c` and `ons-engine-rs` (recipes in meta-opennetsound, `recipes-test`), the
  same threads, options and report; both call libasound the same way (alsa-sys on the
  Rust side). Stripped binaries: 26 KiB in C, 302 KiB in Rust (standard library linked
  statically);
- `ons-streamgen` on the computer sends the streams and checks the ones sent back;
- on PREEMPT_RT the receive path of the network driver runs in its interrupt threads
  (`SCHED_FIFO` 50): the network thread must stay below them (40 by default), above them it
  starves the reception;
- **CPU 0 cannot carry 8 + 8 streams of 250 µs packets** (64,000 packets/s): about 21,000
  packets/s sent at most, and the reception alone saturates it (datagrams dropped by the
  kernel). With 1 ms packets (16,000 packets/s, the AES67 default) nothing is lost; the
  load of the core per sample is the same, so the comparison uses 1 ms packets. Batched
  reception (one socket, `recvmmsg`) is left for `onsd`;
- **at 4 × 4 the platform costs most of CPU 1**: with no stream at all the audio thread
  already uses 73 % of it (three ALSA calls every 83 µs). With 8 + 8 streams and the full
  matrix it reaches 95 to 98 %, with a few late periods every 10 s, in both languages. At
  16 × 2 the same load takes about 50 % of CPU 1;
- time of the core alone per period, 8 + 8 streams, full matrix, 10 s runs (means): 4 × 4,
  34 µs in C and 37 µs in Rust; 16 × 2, 103 µs in C and 115 µs in Rust.

### Step 4: measurements on the board

10 min per run, 8 + 8 streams, L24, 1 ms packets, full 16 × 16 matrix, streams from the
computer and back to it; NAND writes as in ADR-0002 (`dd` of 4 MiB + `sync` in a loop).
Late periods after the start (the first periods after the start are counted apart: one
to three in every run, in both languages).

| Periods | Load | Language | CPU 1 | Core, mean / 99.99 % / max | Wakeup, 99.99 % / max | Wakeups > 1 ms | Late periods |
|---|---|---|---|---|---|---|---|
| 4 × 4 | rest | C | 94.1 % | 33.8 / 92 / 133 µs | 76 µs / 19.7 ms | 3 | 2 |
| 4 × 4 | rest | Rust | 97.8 % | 37.5 / 104 / 183 µs | 86 µs / 26.2 ms | 7 | 23 |
| 4 × 4 | NAND | C | 95.1 % | 34.2 / 96 / 167 µs | 103 µs / 2.7 ms | 17 | 1 |
| 4 × 4 | NAND | Rust | 97.9 % | 38.1 / 89 / 189 µs | 101 µs / 2.6 ms | 17 | 7 |
| 16 × 2 | rest | C | 48.0 % | 102.4 / 156 / 189 µs | 101 / 152 µs | 0 | **0** |
| 16 × 2 | rest | Rust | 53.0 % | 114.5 / 190 / 265 µs | 110 / 163 µs | 0 | **0** |
| 16 × 2 | NAND | C | 51.2 % | 106.4 / 189 / 215 µs | 139 / 212 µs | 0 | **0** |
| 16 × 2 | NAND | Rust | 56.5 % | 118.3 / 215 / 269 µs | 129 / 209 µs | 0 | **0** |

- the network carried everything: about 4.8 million packets each way per run, the streams
  sent back reach the computer without loss (but 2 packets per stream at a late period,
  4 × 4, C, NAND writes); the board drops a few tens to a few hundreds of datagrams per
  run, its receive queue full during the blocking at the start;
- **4 × 4 is saturated in both languages**: 94 to 98 % of CPU 1, late periods and wakeups
  of several milliseconds; it cannot carry this load, whatever the language;
- **16 × 2 carries it in both languages**, without any late period, at rest as under NAND
  writes, with half of CPU 1;
- **the Rust core costs about 11 % more than the C one** (114.5 against 102.4 µs per
  16 × 2 period, 5 points of CPU 1), with longer tails (max 269 against 215 µs); the
  wakeup jitter is the same, it belongs to the platform.
