// SPDX-License-Identifier: MIT
#include "engine.h"

#include <string.h>

#define TO_FLOAT   (1.0f / 2147483648.0f)
#define FROM_FLOAT 2147483648.0f

static inline int32_t to_int(float v)
{
    if (v >= 1.0f) {
        return INT32_MAX;
    }
    if (v <= -1.0f) {
        return INT32_MIN;
    }
    return (int32_t)(v * FROM_FLOAT);
}

bool engine_init(engine_t *e, uint32_t fs_hz, uint32_t frames, uint32_t hw, engine_send_fn send,
                 void *send_ctx)
{
    if (frames == 0u || frames > ENGINE_MAX_FRAMES || hw > ENGINE_MAX_HW) {
        return false;
    }
    memset(e, 0, sizeof(*e));
    e->fs_hz    = fs_hz;
    e->frames   = frames;
    e->hw       = hw;
    e->send     = send;
    e->send_ctx = send_ctx;
    matrix_init(&e->matrix, hw + ENGINE_MAX_RX, hw + ENGINE_MAX_TX);
    for (uint32_t i = 0; i < hw + ENGINE_MAX_RX; i++) {
        e->in_ptr[i] = e->in[i];
    }
    for (uint32_t o = 0; o < hw + ENGINE_MAX_TX; o++) {
        e->out_ptr[o] = e->out[o];
    }
    return true;
}

bool engine_rx_open(engine_t *e, uint32_t rx, jb_store_t *store, uint32_t bytes,
                    uint32_t latency, uint32_t out_delay)
{
    if (rx >= ENGINE_MAX_RX || store == NULL) {
        return false;
    }
    engine_rx_t *r = &e->rx[rx];
    jb_init(&r->jb, store, e->fs_hz, e->frames, bytes);
    /* The resampler reads one sample before its position */
    jb_set_out_delay(&r->jb, out_delay + 1u);
    jb_set_latency(&r->jb, latency, e->frames);
    asrc_init(&r->asrc, 0);
    r->open = true;
    return true;
}

void engine_rx_close(engine_t *e, uint32_t rx)
{
    if (rx < ENGINE_MAX_RX) {
        e->rx[rx].open = false;
    }
}

bool engine_tx_open(engine_t *e, uint32_t tx, uint32_t ssrc, uint8_t payload_type, uint32_t bytes,
                    uint32_t packet, uint32_t first_ts)
{
    if (tx >= ENGINE_MAX_TX || packet == 0u || packet > JB_MAX_LINEAR) {
        return false;
    }
    engine_tx_t *t = &e->tx[tx];
    memset(t, 0, sizeof(*t));
    t->rtp.ssrc         = ssrc;
    t->rtp.payload_type = payload_type;
    t->rtp.bytes        = (uint8_t)(bytes == 3u ? 3u : 2u);
    t->packet           = packet;
    t->ts               = first_ts;
    t->open             = true;
    return true;
}

void engine_tx_close(engine_t *e, uint32_t tx)
{
    if (tx < ENGINE_MAX_TX) {
        e->tx[tx].open = false;
    }
}

void engine_receive(engine_t *e, uint32_t rx, const uint8_t *data, uint32_t len)
{
    rtp_packet_t pkt;
    if (rx >= ENGINE_MAX_RX || !e->rx[rx].open) {
        return;
    }
    engine_rx_t *r = &e->rx[rx];
    if (!rtp_parse(data, len, &pkt)) {
        r->jb.stats.malformed++;
        return;
    }
    /* Between two periods: the arrival time is the start of the next one */
    jb_rx(&r->jb, &pkt, asrc_rd(&r->asrc), 0.0f, NULL);
}

static void send_stream(engine_t *e, uint32_t tx, const float *src)
{
    engine_tx_t *t = &e->tx[tx];
    for (uint32_t f = 0; f < e->frames; f++) {
        t->pcm[t->fill++] = to_int(src[f]);
        if (t->fill == t->packet) {
            uint32_t len = rtp_build(&t->rtp, e->packet, t->ts, t->pcm, t->packet);
            if (e->send != NULL) {
                e->send(e->send_ctx, tx, e->packet, len);
            }
            t->ts += t->packet;
            t->fill = 0;
        }
    }
}

void engine_process(engine_t *e, const int32_t *capture, int32_t *playback)
{
    const uint32_t frames = e->frames;
    const uint32_t hw     = e->hw;

    for (uint32_t c = 0; c < hw; c++) {
        float *dst = e->in[c];
        for (uint32_t f = 0; f < frames; f++) {
            dst[f] = (float)capture[f * hw + c] * TO_FLOAT;
        }
    }

    for (uint32_t i = 0; i < ENGINE_MAX_RX; i++) {
        engine_rx_t *r = &e->rx[i];
        float *dst = e->in[hw + i];
        if (!r->open) {
            memset(dst, 0, frames * sizeof(*dst));
            continue;
        }
        uint32_t rd = asrc_run(&r->asrc, r->jb.ring, JB_MASK, r->jb.ppm, dst, frames);
        jb_tick(&r->jb, rd);
    }

    matrix_run(&e->matrix, e->in_ptr, e->out_ptr, frames);

    for (uint32_t c = 0; c < hw; c++) {
        const float *src = e->out[c];
        for (uint32_t f = 0; f < frames; f++) {
            playback[f * hw + c] = to_int(src[f]);
        }
    }

    for (uint32_t t = 0; t < ENGINE_MAX_TX; t++) {
        if (e->tx[t].open) {
            send_stream(e, t, e->out[hw + t]);
        }
    }
    e->position += frames;
}
