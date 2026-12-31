// SPDX-License-Identifier: MIT
/*
 * RTP (RFC 3550) packets with linear PCM payloads, L16 (RFC 3551) and L24
 * (RFC 3190, AES67): parsing and building. Portable, no dependency.
 *
 * Samples are signed 32-bit, full scale: an L24 sample is its 24 bits in the
 * high bits of the word, an L16 one its 16 bits.
 *
 * The parser comes from the STM32 RTP receiver project of the same author.
 */
#ifndef ONS_RTP_H
#define ONS_RTP_H

#include <stdbool.h>
#include <stdint.h>

#define RTP_HEADER_LEN 12u

typedef struct {
    const uint8_t *payload;
    uint32_t       payload_len; /* bytes, padding removed */
    uint32_t       timestamp;
    uint32_t       ssrc;
    uint16_t       seq;
    uint8_t        payload_type;
    bool           marker;
} rtp_packet_t;

/* Returns false if the datagram is not a well formed RTP packet. */
bool rtp_parse(const uint8_t *data, uint32_t len, rtp_packet_t *out);

/* Sample n of a payload of 'bytes' (2: L16, 3: L24) bytes per sample */
static inline int32_t rtp_sample(const uint8_t *payload, uint32_t bytes, uint32_t n)
{
    const uint8_t *p = payload + bytes * n;
    uint32_t v = ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16);
    if (bytes == 3u) {
        v |= (uint32_t)p[2] << 8;
    }
    return (int32_t)v;
}

typedef struct {
    uint32_t ssrc;
    uint16_t seq;
    uint8_t  payload_type;
    uint8_t  bytes; /* per sample: 2 (L16) or 3 (L24) */
} rtp_stream_t;

/* Writes RTP_HEADER_LEN bytes. Increments seq. */
void rtp_header(rtp_stream_t *s, uint8_t *dst, uint32_t timestamp);

/*
 * Writes the header and n samples, rounded to the payload resolution,
 * returns the length of the packet. Increments seq.
 */
uint32_t rtp_build(rtp_stream_t *s, uint8_t *dst, uint32_t timestamp, const int32_t *pcm,
                   uint32_t n);

#endif
