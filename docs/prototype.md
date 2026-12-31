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

- load of the core: 8 received streams and 8 sent streams, L24, 250 µs packets, full
  16 × 16 matrix; streams from a computer (its own clock: the drift recovery works) and
  back to it;
- 10 min at rest and 10 min under NAND writes, like the measurements of ADR-0002;
- results: xruns and lost periods, CPU 1 time (total and per period, distribution of the
  processing time), wakeup jitter of the audio thread, size of the binary.

## Steps

1. Real-time core in C and its host tests (done).
2. The same core in Rust, the same tests (done).
3. Platform layers (ALSA, sockets, threads) in both languages, Yocto recipes, a stream
   generator on the computer.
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
