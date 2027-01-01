// SPDX-License-Identifier: MIT
/*
 * Cost of each stage of engine_process() on the target, without ALSA or
 * sockets: the same load as the board measurements (8 capture channels,
 * received and sent L24 streams, 1 ms packets, full matrix).
 *
 *   bench_core [-p FRAMES] [-i RX] [-o TX] [-n PERIODS] [-u PACKET] [-c CPU]
 *
 * -c CPU pins it (default 1, the isolated core); run it with chrt -f 80.
 * The stages below repeat engine_process() step by step, with a time stamp
 * between them; the last line times engine_process() itself.
 */
#define _GNU_SOURCE
#include <math.h>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "engine.h"

enum { ST_RECEIVE, ST_CAPTURE, ST_ASRC, ST_TICK, ST_MATRIX, ST_PLAYBACK, ST_SEND, ST_COUNT };
static const char *const stage_name[ST_COUNT] = {
    "receive", "capture", "asrc", "jb_tick", "matrix", "playback", "send",
};

struct stat {
    unsigned long long sum, max, n;
};

static struct stat stages[ST_COUNT], whole, whole_rx;
static unsigned long long sent;

static unsigned long long now_ns(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (unsigned long long)t.tv_sec * 1000000000ull + (unsigned long long)t.tv_nsec;
}

static void add(struct stat *s, unsigned long long ns)
{
    s->sum += ns;
    s->n++;
    if (ns > s->max)
        s->max = ns;
}

static void on_send(void *ctx, uint32_t tx, const uint8_t *packet, uint32_t len)
{
    (void)ctx;
    (void)tx;
    (void)packet;
    (void)len;
    sent++;
}

static inline int32_t to_int(float v)
{
    if (v >= 1.0f)
        return INT32_MAX;
    if (v <= -1.0f)
        return INT32_MIN;
    return (int32_t)(v * 2147483648.0f);
}

/* engine_process() with a time stamp between stages */
static void process_staged(engine_t *e, const int32_t *capture, int32_t *playback,
                           unsigned long long t0)
{
    const uint32_t frames = e->frames, hw = e->hw;
    unsigned long long t1, t;
    unsigned long long asrc = 0, tick = 0;

    for (uint32_t c = 0; c < hw; c++)
        for (uint32_t f = 0; f < frames; f++)
            e->in[c][f] = (float)capture[f * hw + c] * (1.0f / 2147483648.0f);
    t1 = now_ns();
    add(&stages[ST_CAPTURE], t1 - t0);

    for (uint32_t i = 0; i < ENGINE_MAX_RX; i++) {
        engine_rx_t *r = &e->rx[i];
        float *dst = e->in[hw + i];
        if (!r->open) {
            memset(dst, 0, frames * sizeof(*dst));
            continue;
        }
        t = now_ns();
        uint32_t rd = asrc_run(&r->asrc, r->jb.ring, JB_MASK, r->jb.ppm, dst, frames);
        unsigned long long m = now_ns();
        jb_tick(&r->jb, rd);
        asrc += m - t;
        tick += now_ns() - m;
    }
    add(&stages[ST_ASRC], asrc);
    add(&stages[ST_TICK], tick);

    t = now_ns();
    matrix_run(&e->matrix, e->in_ptr, e->out_ptr, frames);
    t1 = now_ns();
    add(&stages[ST_MATRIX], t1 - t);

    for (uint32_t c = 0; c < hw; c++)
        for (uint32_t f = 0; f < frames; f++)
            playback[f * hw + c] = to_int(e->out[c][f]);
    t = now_ns();
    add(&stages[ST_PLAYBACK], t - t1);

    for (uint32_t x = 0; x < ENGINE_MAX_TX; x++) {
        engine_tx_t *tx = &e->tx[x];
        if (!tx->open)
            continue;
        for (uint32_t f = 0; f < frames; f++) {
            tx->pcm[tx->fill++] = to_int(e->out[hw + x][f]);
            if (tx->fill == tx->packet) {
                uint32_t len = rtp_build(&tx->rtp, e->packet, tx->ts, tx->pcm, tx->packet);
                on_send(NULL, x, e->packet, len);
                tx->ts += tx->packet;
                tx->fill = 0;
            }
        }
    }
    add(&stages[ST_SEND], now_ns() - t);
    e->position += frames;
}

static void print(const char *name, const struct stat *s, unsigned frames)
{
    double mean = s->n ? (double)s->sum / (double)s->n / 1000.0 : 0.0;
    printf("%-10s mean %8.2f us  %6.3f us/frame  max %8.2f us\n", name, mean,
           mean / frames, (double)s->max / 1000.0);
}

int main(int argc, char **argv)
{
    unsigned frames = 16, n_rx = 8, n_tx = 8, packet = 48, hw = 8;
    unsigned long long periods = 200000;
    int cpu = 1;
    int c;

    while ((c = getopt(argc, argv, "p:i:o:n:u:c:")) != -1) {
        switch (c) {
        case 'p': frames = (unsigned)atoi(optarg); break;
        case 'i': n_rx = (unsigned)atoi(optarg); break;
        case 'o': n_tx = (unsigned)atoi(optarg); break;
        case 'n': periods = strtoull(optarg, NULL, 0); break;
        case 'u': packet = (unsigned)atoi(optarg); break;
        case 'c': cpu = atoi(optarg); break;
        default:
            fprintf(stderr, "usage: %s [-p frames] [-i rx] [-o tx] [-n periods] [-u packet] [-c cpu]\n",
                    argv[0]);
            return 2;
        }
    }

    static engine_t e;
    static jb_store_t store[ENGINE_MAX_RX];
    static rtp_stream_t src[ENGINE_MAX_RX];
    static uint8_t pkt[ENGINE_MAX_PACKET];
    static int32_t pcm[JB_MAX_LINEAR];
    int32_t *capture = calloc(frames * hw, sizeof(int32_t));
    int32_t *playback = calloc(frames * hw, sizeof(int32_t));
    uint32_t n_in = hw + n_rx;
    float phase = 0.0f;

    cpu_set_t set;
    CPU_ZERO(&set);
    CPU_SET(cpu, &set);
    if (sched_setaffinity(0, sizeof(set), &set) < 0)
        perror("sched_setaffinity");
    if (!capture || !playback || !engine_init(&e, 48000, frames, hw, on_send, NULL))
        return 1;
    for (unsigned i = 0; i < n_rx; i++) {
        engine_rx_open(&e, i, &store[i], 3, 144, 2 * frames);
        src[i] = (rtp_stream_t){ .ssrc = 0x47454E00u + i, .payload_type = 96, .bytes = 3 };
    }
    for (unsigned t = 0; t < n_tx; t++)
        engine_tx_open(&e, t, 0x4F4E5300u + t, 96, 3, packet, 0x10000000u * t);
    for (unsigned o = 0; o < hw + n_tx; o++)
        for (unsigned i = 0; i < n_in; i++)
            matrix_set(&e.matrix, o, i, 1.0f / (float)n_in);

    unsigned long long sample = 0, next_packet = 0;
    for (unsigned long long p = 0; p < 2 * periods; p++) {
        /* Capture: a sine on every channel */
        for (unsigned f = 0; f < frames; f++) {
            int32_t v = (int32_t)(sinf(phase) * 0.25f * 2147483647.0f);
            phase += 0.0327f;
            if (phase > 6.2831853f)
                phase -= 6.2831853f;
            for (unsigned ch = 0; ch < hw; ch++)
                capture[f * hw + ch] = v;
        }
        unsigned long long t0 = now_ns();
        /* The packets of the streams arrive when a whole packet has elapsed */
        while (sample >= next_packet + packet) {
            for (unsigned i = 0; i < n_rx; i++) {
                for (unsigned k = 0; k < packet; k++)
                    pcm[k] = (int32_t)(sinf(0.05f * (float)(next_packet + k) * (float)(i + 1)) *
                                       0.25f * 2147483647.0f);
                uint32_t len = rtp_build(&src[i], pkt, (uint32_t)next_packet, pcm, packet);
                engine_receive(&e, i, pkt, len);
            }
            next_packet += packet;
        }
        unsigned long long t1 = now_ns();
        /* Alternate: staged periods, and whole engine_process() calls */
        if (p & 1) {
            engine_process(&e, capture, playback);
            unsigned long long t2 = now_ns();
            add(&whole, t2 - t1);
            add(&whole_rx, t2 - t0);
        } else {
            add(&stages[ST_RECEIVE], t1 - t0);
            process_staged(&e, capture, playback, t1);
        }
        sample += frames;
    }

    printf("%u frames, %u capture channels, %u rx, %u tx, packet %u, %llu periods\n", frames, hw,
           n_rx, n_tx, packet, periods);
    for (int s = 0; s < ST_COUNT; s++)
        print(stage_name[s], &stages[s], frames);
    print("process", &whole, frames);
    print("rx+process", &whole_rx, frames);
    printf("sent %llu packets\n", sent);
    return 0;
}
