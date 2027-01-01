# OpenNetSound audio engine

*[Version française](README-fr.md)*

Real-time audio engine of OpenNetSound: it exchanges the audio of the board (ALSA) with
RTP streams over the network, through a gain matrix, with a latency of about 1 ms
([ADR-0002](https://github.com/Paul-Goulpie/OpenNetSound-yocto/blob/wrynose/docs/adr/0002-latency-budget-and-audio-engine.md)).

This repository holds for now the **prototype** that chooses its language: the same
real-time core written in C and in Rust, run by the same platform layer and measured on
the board. See [docs/prototype.md](docs/prototype.md).

## Layout

```
c/
├── core/          real-time core, C11, no OS dependency (portable to the Cortex-M4)
│   ├── rtp.c      RTP parsing and building, L16 and L24
│   ├── jitter_buffer.c   jitter buffer and clock recovery (drift in ppm)
│   ├── asrc.c     resampler of the received streams, cubic, driven by the drift
│   ├── matrix.c   gain matrix
│   ├── spsc.h     lock-free queue between the network and audio threads
│   └── engine.c   one period: capture, received streams, matrix, playback, sent streams
├── tests/         host tests and simulation (clock drift, jitter, loss, reordering, stalls)
├── linux/         platform layer: program ons-engine-c (ALSA, UDP, threads, measurements)
├── bench/         bench_core: cost of each stage of the core, run on the board
└── Makefile       make test, make engine, make bench, make m4 (Cortex-M4 build of the core)
rust/
├── core/          the same core in Rust (no_std, crate ons-core), translated from the C one
│   └── tests/     the same host tests
├── linux/         the same platform layer: program ons-engine-rs (libasound through alsa-sys)
Makefile           make test, make compare (both cores give the same samples), make m4
tools/             ons-streamgen: RTP streams to the board and back, run on the computer;
                   ons-prof: sampling profile of a CPU of the board (perf_event_open)
docs/              design of the prototype
```

The RTP parser and the jitter buffer come from the STM32 RTP receiver and sender projects
of the same author, adapted: 32-bit samples (L16 and L24), and the recovered drift drives a
resampler instead of the period of a DAC timer, since the audio clock of the board is fixed
(ADR-0003).

## Usage

    make test      # host tests of both cores
    make compare   # check that the C and Rust cores compute exactly the same samples
    make m4        # build both cores for the Cortex-M4 (arm-none-eabi-gcc,
                   # rust target thumbv7em-none-eabihf)
    make tools     # stream generator for the computer: build/ons-streamgen

On the board, `ons-engine-c -h` (or `ons-engine-rs -h`, the same options) lists the options (device, period, CPUs and priorities,
streams, matrix); at the end it prints the lost periods, the processing time of a period,
the wakeup jitter of the audio thread, its CPU time and the state of each received stream.
On the computer, `ons-streamgen -d BOARD` sends the streams and receives the ones the board
sends back.

## License

MIT, see [COPYING.MIT](COPYING.MIT).
