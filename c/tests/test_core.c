// SPDX-License-Identifier: MIT
/*
 * Host tests of the real-time core: RTP, resampler, gain matrix, and a
 * simulation of a received stream (sender with its own clock, network jitter,
 * loss, reordering, stalls) read by the resampler like the engine does, and
 * of the whole engine.
 */
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "asrc.h"
#include "engine.h"
#include "jitter_buffer.h"
#include "matrix.h"
#include "rtp.h"

#define FS     48000.0
#define PERIOD 4u
#define MAXQ   8192u

static int failures;

#define CHECK(cond, ...)                                  \
    do {                                                  \
        if (!(cond)) {                                    \
            failures++;                                   \
            printf("  FAIL %s:%d ", __FILE__, __LINE__);  \
            printf(__VA_ARGS__);                          \
            printf("\n");                                 \
        }                                                 \
    } while (0)

/* Same pseudo-random sequence as the Rust tests (xorshift32) */
static uint32_t rnd_state = 1;

static void rnd_seed(uint32_t seed)
{
    rnd_state = seed;
}

static double rnd(void)
{
    rnd_state ^= rnd_state << 13;
    rnd_state ^= rnd_state >> 17;
    rnd_state ^= rnd_state << 5;
    return (double)rnd_state / 4294967296.0;
}

/*
 * Checksum (FNV-1a) of the outputs: the Rust tests print the same one when
 * their core computes exactly the same samples.
 */
static uint32_t fnv(uint32_t h, uint32_t v)
{
    for (int i = 0; i < 4; i++) {
        h ^= (v >> (8 * i)) & 0xFFu;
        h *= 16777619u;
    }
    return h;
}

static uint32_t float_bits(float f)
{
    uint32_t u;
    memcpy(&u, &f, sizeof(u));
    return u;
}

#define FNV_START 2166136261u

/* Test signal of the sender: sine at 'hz', -6 dBFS, sample k of its clock */
static double tone(double hz, uint32_t k)
{
    return 0.5 * sin(2.0 * M_PI * hz * (double)k / FS);
}

static void test_rtp(void)
{
    printf("rtp\n");
    rtp_stream_t s = { .ssrc = 0x11223344u, .seq = 0xFFFFu, .payload_type = 97, .bytes = 3 };
    int32_t pcm[4] = { INT32_MAX, INT32_MIN, 0x123456F8, -0x123456F8 };
    uint8_t buf[64];
    uint32_t len = rtp_build(&s, buf, 0xCAFEBABEu, pcm, 4);
    CHECK(len == 12u + 12u, "L24 length %u", len);
    CHECK(s.seq == 0, "seq wraps");

    rtp_packet_t p;
    CHECK(rtp_parse(buf, len, &p), "parse");
    CHECK(p.ssrc == 0x11223344u && p.seq == 0xFFFFu && p.timestamp == 0xCAFEBABEu &&
          p.payload_type == 97 && p.payload_len == 12u, "header");
    CHECK(rtp_sample(p.payload, 3, 0) == 0x7FFFFF00, "full scale kept: %08x",
          (unsigned)rtp_sample(p.payload, 3, 0));
    CHECK(rtp_sample(p.payload, 3, 1) == INT32_MIN, "negative full scale");
    CHECK(rtp_sample(p.payload, 3, 2) == 0x12345700, "rounded: %08x",
          (unsigned)rtp_sample(p.payload, 3, 2));
    CHECK(rtp_sample(p.payload, 3, 3) == -0x12345700, "rounded negative: %08x",
          (unsigned)rtp_sample(p.payload, 3, 3));

    s.bytes = 2;
    len = rtp_build(&s, buf, 1, pcm, 4);
    CHECK(len == 12u + 8u, "L16 length");
    CHECK(rtp_parse(buf, len, &p) && rtp_sample(p.payload, 2, 2) == 0x12340000,
          "L16 rounded: %08x", (unsigned)rtp_sample(p.payload, 2, 2));

    buf[0] = 0x40; /* version 1 */
    CHECK(!rtp_parse(buf, len, &p), "version");
    buf[0] = 0xA0; /* padding of 0 */
    buf[len - 1] = 0;
    CHECK(!rtp_parse(buf, len, &p), "padding 0");
    CHECK(!rtp_parse(buf, 11, &p), "short");
}

static void test_asrc(void)
{
    printf("asrc\n");
    static int32_t ring[4096];
    for (uint32_t i = 0; i < 4096u; i++) {
        ring[i] = (int32_t)lrint(tone(1000.0, i) * 2147483648.0);
    }
    const float ppm[] = { 0.0f, 250.0f, -250.0f };
    for (unsigned k = 0; k < 3u; k++) {
        asrc_t a;
        asrc_init(&a, 10);
        float out[PERIOD];
        double err = 0.0, sig = 0.0, x = 11.0; /* first sample read: rd + 1 */
        for (uint32_t n = 0; n < 3000u; n += PERIOD) {
            asrc_run(&a, ring, 4095u, ppm[k], out, PERIOD);
            for (uint32_t i = 0; i < PERIOD; i++) {
                double ideal = 0.5 * sin(2.0 * M_PI * 1000.0 * x / FS);
                err += (out[i] - ideal) * (out[i] - ideal);
                sig += ideal * ideal;
                x += 1.0 + ppm[k] * 1e-6;
            }
        }
        double snr = 10.0 * log10(sig / err);
        printf("  %+6.1f ppm  1 kHz  SNR %.1f dB\n", (double)ppm[k], snr);
        CHECK(snr > 80.0, "SNR %.1f dB", snr);
    }
}

static void test_matrix(void)
{
    printf("matrix\n");
    static matrix_t m;
    float a[4] = { 1, 2, 3, 4 }, b[4] = { 10, 20, 30, 40 }, o0[4], o1[4], o2[4];
    const float *in[2] = { a, b };
    float *out[3] = { o0, o1, o2 };
    matrix_init(&m, 2, 3);
    matrix_set(&m, 0, 0, 1.0f);
    matrix_set(&m, 1, 0, 0.5f);
    matrix_set(&m, 1, 1, 0.1f);
    matrix_run(&m, in, out, 4);
    CHECK(o0[3] == 4.0f && fabsf(o1[2] - 4.5f) < 1e-6f && o2[1] == 0.0f, "mix");
    matrix_set(&m, 1, 0, 0.0f);
    matrix_run(&m, in, out, 4);
    CHECK(fabsf(o1[3] - 4.0f) < 1e-6f && m.n_used[1] == 1u, "gain removed");
}

/* --- received stream ---------------------------------------------------- */

typedef struct {
    const char *name;
    uint32_t packet;      /* samples */
    double   ppm;         /* sender clock offset relative to the receiver */
    double   jitter_us;   /* uniform network delay */
    double   loss;        /* probability */
    double   reorder;     /* probability */
    double   stall_at;    /* seconds, 0: none */
    double   stall_ms;
    double   restart_at;  /* new SSRC, 0: none */
    double   seconds;
    uint32_t latency;
    uint32_t bytes;
    bool     clean;       /* no concealment expected in the second half */
} scenario_t;

typedef struct {
    double   at;
    uint32_t len;
    uint8_t  data[RTP_HEADER_LEN + 3u * JB_MAX_LINEAR];
} dgram_t;

static void make_packet(dgram_t *d, rtp_stream_t *s, uint32_t ts, uint32_t k, uint32_t n)
{
    int32_t pcm[JB_MAX_LINEAR];
    for (uint32_t i = 0; i < n; i++) {
        pcm[i] = (int32_t)lrint(tone(440.0, k + i) * 2147483648.0);
    }
    d->len = rtp_build(s, d->data, ts, pcm, n);
}

static void run(const scenario_t *s)
{
    static jb_t jb;
    static jb_store_t store;
    static dgram_t q[MAXQ];
    uint32_t qh = 0, qt = 0;

    rnd_seed(1);
    jb_init(&jb, &store, (uint32_t)FS, PERIOD, s->bytes);
    jb_set_out_delay(&jb, 1);
    jb_set_latency(&jb, s->latency, PERIOD);
    asrc_t a;
    asrc_init(&a, 0);

    rtp_stream_t tx = { .ssrc = 0x1234, .seq = 65000, .payload_type = 96,
                        .bytes = (uint8_t)s->bytes };
    const uint32_t ts0 = 0xFFFFF000u; /* crosses the 32-bit wrap */
    const double fs_tx = FS * (1.0 + s->ppm * 1e-6);
    const double period = PERIOD / FS;
    double t = 0.0, sent_until = 0.0, last_arrival = 0.0, max_step = 0.0, prev = 0.0;
    double ppm_lo = 1e9, ppm_hi = -1e9;
    uint32_t k = 0, mid_concealed = 0;
    bool restarted = false, mid = false;
    float out[PERIOD];
    uint32_t sum = FNV_START;

    while (t < s->seconds) {
        /* packets produced up to the start of this period */
        while (sent_until <= t + period) {
            double sent = (double)(k + s->packet) / fs_tx;
            sent_until = sent;
            if (s->restart_at > 0 && sent > s->restart_at && !restarted) {
                restarted = true;
                tx.ssrc++;
                tx.seq = 7;
            }
            if (rnd() >= s->loss) {
                dgram_t *d = &q[qh % MAXQ];
                make_packet(d, &tx, ts0 + k, k, s->packet);
                d->at = sent + rnd() * s->jitter_us * 1e-6;
                if (s->stall_at > 0 && sent > s->stall_at &&
                    sent < s->stall_at + s->stall_ms * 1e-3) {
                    d->at = s->stall_at + s->stall_ms * 1e-3;
                }
                if (d->at < last_arrival) {
                    d->at = last_arrival; /* FIFO network */
                }
                last_arrival = d->at;
                qh++;
                if (rnd() < s->reorder && qh - qt >= 2u) { /* swap with the previous one */
                    dgram_t tmp = q[(qh - 2u) % MAXQ];
                    double at_a = tmp.at, at_b = d->at;
                    q[(qh - 2u) % MAXQ] = *d;
                    *d = tmp;
                    q[(qh - 2u) % MAXQ].at = at_a;
                    d->at = at_b;
                }
            } else {
                tx.seq++;
            }
            k += s->packet;
        }

        /* the engine handles the packets arrived before the period starts */
        while (qt != qh && q[qt % MAXQ].at < t) {
            dgram_t *d = &q[qt++ % MAXQ];
            rtp_packet_t p;
            CHECK(rtp_parse(d->data, d->len, &p), "parse");
            jb_rx(&jb, &p, asrc_rd(&a), 0.0f, NULL);
        }

        uint32_t rd = asrc_run(&a, jb.ring, JB_MASK, jb.ppm, out, PERIOD);
        jb_tick(&jb, rd);
        for (uint32_t i = 0; i < PERIOD; i++) {
            sum = fnv(sum, float_bits(out[i]));
            double step = fabs((double)out[i] - prev);
            prev = out[i];
            if (mid && step > max_step) {
                max_step = step;
            }
        }
        t += period;

        if (!mid && t > s->seconds / 2) {
            mid = true;
            mid_concealed = jb.stats.concealed;
        }
        if (mid && t > s->seconds * 0.75) {
            ppm_lo = fmin(ppm_lo, jb.ppm);
            ppm_hi = fmax(ppm_hi, jb.ppm);
        }
    }

    jb_snapshot_t snap;
    jb_snapshot(&jb, &snap, false);
    const jb_stats_t *st = &snap.stats;
    uint32_t late_concealed = st->concealed - mid_concealed;
    printf("  %-20s ppm %+7.2f (%+.2f..%+.2f) latency %5.1f margin %5.1f/%5.1f lost %u late %u "
           "reord %u conceal %u/%u resync %u(%s) step %.4f\n",
           s->name, (double)snap.ppm, ppm_lo, ppm_hi, (double)snap.latency,
           (double)snap.margin_f, (double)snap.target, st->lost, st->late, st->reordered,
           st->concealed, late_concealed, st->resyncs, jb_resync_name(snap.resync_last),
           max_step);
    printf("  %-20s checksum %08x\n", s->name, fnv(sum, float_bits(jb.ppm)));
    CHECK(st->underruns == 0, "underruns %u", st->underruns);
    CHECK(fabs(snap.ppm - s->ppm) < 10.0, "ppm %.2f, sender %.2f", (double)snap.ppm, s->ppm);
    if (s->clean) {
        CHECK(late_concealed == 0, "concealed %u in the second half", late_concealed);
        /* a 440 Hz sine at -6 dBFS moves by at most 0.029 per sample */
        CHECK(max_step < 0.03, "output step %.4f: glitch", max_step);
    }
}

static void test_jitter_buffer(void)
{
    printf("jitter buffer + resampler\n");
    static const scenario_t scenarios[] = {
        { "clean L24 250us", 12, 0, 0, 0, 0, 0, 0, 0, 20, 48, 3, true },
        { "+100 ppm, 200us", 12, 100, 200, 0, 0, 0, 0, 0, 30, 48, 3, true },
        { "-150 ppm, 500us", 12, -150, 500, 0, 0, 0, 0, 0, 30, 96, 3, true },
        { "L16 1ms, +50 ppm", 48, 50, 300, 0, 0, 0, 0, 0, 30, 96, 2, true },
        { "loss 1%", 12, 30, 200, 0.01, 0, 0, 0, 0, 20, 48, 3, false },
        { "reorder 2%", 12, -30, 200, 0, 0.02, 0, 0, 0, 20, 96, 3, true },
        { "stall 20 ms", 12, 20, 200, 0, 0, 5, 20, 0, 20, 48, 3, false },
        { "sender restart", 12, 40, 200, 0, 0, 0, 0, 6, 20, 48, 3, true },
    };
    for (unsigned i = 0; i < sizeof(scenarios) / sizeof(scenarios[0]); i++) {
        run(&scenarios[i]);
    }
}

/* --- engine ------------------------------------------------------------- */

typedef struct {
    uint32_t sum;
    uint32_t packets;
    uint32_t ts_next;
    uint32_t sample;      /* capture sample expected next */
    uint32_t mismatches;
} sent_t;

/* Capture channel 0: a ramp that tells the sample index */
static int32_t ramp(uint32_t n)
{
    return (int32_t)((n & 0xFFFFu) << 12);
}

static void on_send(void *ctx, uint32_t tx, const uint8_t *packet, uint32_t len)
{
    sent_t *s = ctx;
    rtp_packet_t p;
    for (uint32_t i = 0; i < len; i++) {
        s->sum = fnv(s->sum, packet[i]);
    }
    if (tx != 0 || !rtp_parse(packet, len, &p)) {
        s->mismatches++;
        return;
    }
    if (s->packets != 0 && p.timestamp != s->ts_next) {
        s->mismatches++;
    }
    uint32_t n = p.payload_len / 3u;
    for (uint32_t i = 0; i < n; i++) {
        if (rtp_sample(p.payload, 3, i) != ramp(s->sample++)) {
            s->mismatches++;
        }
    }
    s->ts_next = p.timestamp + n;
    s->packets++;
}

static void test_engine(void)
{
    printf("engine\n");
    static engine_t e;
    static jb_store_t store;
    sent_t sent = { .sum = FNV_START };
    uint32_t sum = FNV_START;
    const uint32_t hw = 8;
    CHECK(engine_init(&e, (uint32_t)FS, PERIOD, hw, on_send, &sent), "init");
    CHECK(engine_rx_open(&e, 0, &store, 3, 48, 16), "rx open");
    CHECK(engine_tx_open(&e, 0, 0xABCD, 97, 3, 12, 1000), "tx open");
    matrix_set(&e.matrix, 0, hw + 0, 1.0f);     /* received stream 0 -> playback 0 */
    matrix_set(&e.matrix, hw + 0, 0, 1.0f);     /* capture 0 -> sent stream 0 */

    rtp_stream_t s = { .ssrc = 0x55, .payload_type = 97, .bytes = 3 };
    int32_t capture[PERIOD * 8], playback[PERIOD * 8];
    dgram_t d;
    double peak = 0.0, err = 0.0, sig = 0.0;
    uint32_t k = 0;
    int32_t lag = -1;
    static float history[48000];

    for (uint32_t period = 0; period < 48000u / PERIOD; period++) {
        /* a 250 us packet every 3 periods, same clock as ours */
        if (period % 3u == 0u) {
            make_packet(&d, &s, 5000u + k, k, 12);
            engine_receive(&e, 0, d.data, d.len);
            k += 12;
        }
        for (uint32_t f = 0; f < PERIOD; f++) {
            for (uint32_t c = 0; c < hw; c++) {
                capture[f * hw + c] = c == 0 ? ramp(period * PERIOD + f) : 0;
            }
        }
        engine_process(&e, capture, playback);
        for (uint32_t f = 0; f < PERIOD; f++) {
            uint32_t n = period * PERIOD + f;
            sum = fnv(sum, (uint32_t)playback[f * hw]);
            double v = (double)playback[f * hw] / 2147483648.0;
            history[n] = (float)v;
            peak = fmax(peak, fabs(v));
        }
    }
    /* find the delay of the received stream: playback n = sender sample n - lag */
    double best = 1e9;
    for (int32_t l = 0; l < 200; l++) {
        double e2 = 0.0;
        for (uint32_t n = 40000; n < 48000; n++) {
            double ideal = tone(440.0, n - (uint32_t)l);
            e2 += (history[n] - ideal) * (history[n] - ideal);
        }
        if (e2 < best) {
            best = e2;
            lag = l;
        }
    }
    for (uint32_t n = 40000; n < 48000; n++) {
        double ideal = tone(440.0, n - (uint32_t)lag);
        err += (history[n] - ideal) * (history[n] - ideal);
        sig += ideal * ideal;
    }
    jb_snapshot_t snap;
    jb_snapshot(&e.rx[0].jb, &snap, false);
    printf("  playback: peak %.3f, lag %d samples, SNR %.1f dB, ppm %+.2f; "
           "sent: %u packets, %u mismatches\n",
           peak, lag, 10.0 * log10(sig / err), (double)snap.ppm, sent.packets, sent.mismatches);
    printf("  engine               checksum %08x %08x\n", sum, sent.sum);
    CHECK(fabs(peak - 0.5) < 0.01, "peak %.3f", peak);
    CHECK(10.0 * log10(sig / err) > 60.0, "SNR");
    CHECK(sent.packets == 48000u / 12u, "packets %u", sent.packets);
    CHECK(sent.mismatches == 0, "sent samples differ");
}

int main(void)
{
    test_rtp();
    test_asrc();
    test_matrix();
    test_jitter_buffer();
    test_engine();
    printf(failures ? "%d FAILURE(S)\n" : "all tests passed\n", failures);
    return failures != 0;
}
