// SPDX-License-Identifier: MIT
/*
 * Real-time core of the audio engine (ADR-0002), free of any OS dependency so
 * that it can run on the Cortex-M4 (ADR-0006): the platform layer (ALSA and
 * sockets on Linux) calls it once per period and hands it the received
 * packets; it calls back to send packets.
 *
 * Each period:
 *   capture (hw channels) ----------------------\
 *   received streams: jitter buffer -> ASRC ----+-> gain matrix -+-> playback
 *                                                                \-> sent streams (RTP)
 *
 * Matrix inputs: the hw capture channels, then the received streams.
 * Matrix outputs: the hw playback channels, then the sent streams.
 * Streams are mono (ADR-0004), L16 or L24.
 *
 * All calls are made from the audio thread.
 */
#ifndef ONS_ENGINE_H
#define ONS_ENGINE_H

#include <stdbool.h>
#include <stdint.h>

#include "asrc.h"
#include "jitter_buffer.h"
#include "matrix.h"
#include "rtp.h"

#define ENGINE_MAX_HW     8u
#define ENGINE_MAX_RX     16u
#define ENGINE_MAX_TX     16u
#define ENGINE_MAX_FRAMES 64u
#define ENGINE_MAX_PACKET (RTP_HEADER_LEN + 3u * JB_MAX_LINEAR)

/* Called for each packet to send, from engine_process() */
typedef void (*engine_send_fn)(void *ctx, uint32_t tx, const uint8_t *packet, uint32_t len);

typedef struct {
    bool       open;
    jb_t       jb;
    asrc_t     asrc;
} engine_rx_t;

typedef struct {
    bool         open;
    rtp_stream_t rtp;
    uint32_t     packet;    /* samples per packet */
    uint32_t     fill;      /* samples waiting in pcm */
    uint32_t     ts;        /* timestamp of pcm[0] */
    int32_t      pcm[JB_MAX_LINEAR];
} engine_tx_t;

typedef struct {
    uint32_t       fs_hz;
    uint32_t       frames;      /* period */
    uint32_t       hw;          /* channels of the device */
    uint32_t       position;    /* frames processed since the start */
    matrix_t       matrix;
    engine_rx_t    rx[ENGINE_MAX_RX];
    engine_tx_t    tx[ENGINE_MAX_TX];
    engine_send_fn send;
    void          *send_ctx;
    float          in[ENGINE_MAX_HW + ENGINE_MAX_RX][ENGINE_MAX_FRAMES];
    float          out[ENGINE_MAX_HW + ENGINE_MAX_TX][ENGINE_MAX_FRAMES];
    const float   *in_ptr[ENGINE_MAX_HW + ENGINE_MAX_RX];
    float         *out_ptr[ENGINE_MAX_HW + ENGINE_MAX_TX];
    uint8_t        packet[ENGINE_MAX_PACKET];
} engine_t;

/* Returns false if the configuration is out of range */
bool engine_init(engine_t *e, uint32_t fs_hz, uint32_t frames, uint32_t hw, engine_send_fn send,
                 void *send_ctx);

/*
 * Received stream 'rx' (matrix input hw + rx): bytes 2 (L16) or 3 (L24),
 * latency from the sender timestamp to the converter output and the delay of
 * the output (playback buffer and converter), in samples.
 */
bool engine_rx_open(engine_t *e, uint32_t rx, jb_store_t *store, uint32_t bytes,
                    uint32_t latency, uint32_t out_delay);
void engine_rx_close(engine_t *e, uint32_t rx);

/* Sent stream 'tx' (matrix output hw + tx), 'packet' samples per packet */
bool engine_tx_open(engine_t *e, uint32_t tx, uint32_t ssrc, uint8_t payload_type, uint32_t bytes,
                    uint32_t packet, uint32_t first_ts);
void engine_tx_close(engine_t *e, uint32_t tx);

/* A datagram for received stream 'rx', between two periods */
void engine_receive(engine_t *e, uint32_t rx, const uint8_t *data, uint32_t len);

/* One period: 'frames' frames of 'hw' interleaved full scale samples each way */
void engine_process(engine_t *e, const int32_t *capture, int32_t *playback);

#endif
