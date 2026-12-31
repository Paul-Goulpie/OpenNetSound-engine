// SPDX-License-Identifier: MIT
#include "rtp.h"

static uint32_t be32(const uint8_t *p)
{
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
           ((uint32_t)p[2] << 8) | (uint32_t)p[3];
}

static uint16_t be16(const uint8_t *p)
{
    return (uint16_t)(((uint32_t)p[0] << 8) | p[1]);
}

static void put32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v >> 24);
    p[1] = (uint8_t)(v >> 16);
    p[2] = (uint8_t)(v >> 8);
    p[3] = (uint8_t)v;
}

bool rtp_parse(const uint8_t *data, uint32_t len, rtp_packet_t *out)
{
    if (len < RTP_HEADER_LEN || (data[0] >> 6) != 2u) {
        return false;
    }

    uint32_t offset = RTP_HEADER_LEN + 4u * (data[0] & 0x0Fu); /* CSRC list */

    if (data[0] & 0x10u) { /* header extension */
        if (len < offset + 4u) {
            return false;
        }
        offset += 4u + 4u * be16(&data[offset + 2u]);
    }
    if (len < offset) {
        return false;
    }
    if (data[0] & 0x20u) { /* padding: last byte holds its length */
        uint32_t pad = data[len - 1u];
        if (pad == 0u || pad > len - offset) {
            return false;
        }
        len -= pad;
    }

    out->payload      = data + offset;
    out->payload_len  = len - offset;
    out->marker       = (data[1] & 0x80u) != 0u;
    out->payload_type = data[1] & 0x7Fu;
    out->seq          = be16(&data[2]);
    out->timestamp    = be32(&data[4]);
    out->ssrc         = be32(&data[8]);
    return true;
}

void rtp_header(rtp_stream_t *s, uint8_t *dst, uint32_t timestamp)
{
    dst[0] = 0x80; /* version 2, nothing optional */
    dst[1] = s->payload_type & 0x7Fu;
    dst[2] = (uint8_t)(s->seq >> 8);
    dst[3] = (uint8_t)s->seq;
    put32(dst + 4, timestamp);
    put32(dst + 8, s->ssrc);
    s->seq++;
}

uint32_t rtp_build(rtp_stream_t *s, uint8_t *dst, uint32_t timestamp, const int32_t *pcm,
                   uint32_t n)
{
    rtp_header(s, dst, timestamp);
    uint8_t *p = dst + RTP_HEADER_LEN;
    const uint32_t bytes = s->bytes == 3u ? 3u : 2u;
    const int64_t  half  = (int64_t)1 << (31 - 8 * bytes); /* rounding */
    for (uint32_t i = 0; i < n; i++, p += bytes) { /* big-endian */
        int64_t r = (int64_t)pcm[i] + half;
        uint32_t v = (uint32_t)(r > INT32_MAX ? INT32_MAX : r);
        p[0] = (uint8_t)(v >> 24);
        p[1] = (uint8_t)(v >> 16);
        if (bytes == 3u) {
            p[2] = (uint8_t)(v >> 8);
        }
    }
    return RTP_HEADER_LEN + bytes * n;
}
