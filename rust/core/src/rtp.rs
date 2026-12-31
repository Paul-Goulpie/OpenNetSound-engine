// SPDX-License-Identifier: MIT
//! RTP (RFC 3550) packets with linear PCM payloads, L16 (RFC 3551) and L24
//! (RFC 3190, AES67): parsing and building.
//!
//! Samples are signed 32-bit, full scale: an L24 sample is its 24 bits in the
//! high bits of the word, an L16 one its 16 bits.

pub const HEADER_LEN: usize = 12;

#[derive(Clone, Copy, Debug)]
pub struct Packet<'a> {
    /// Padding removed
    pub payload: &'a [u8],
    pub timestamp: u32,
    pub ssrc: u32,
    pub seq: u16,
    pub payload_type: u8,
    pub marker: bool,
}

fn be32(p: &[u8]) -> u32 {
    u32::from_be_bytes([p[0], p[1], p[2], p[3]])
}

fn be16(p: &[u8]) -> u16 {
    u16::from_be_bytes([p[0], p[1]])
}

/// None if the datagram is not a well formed RTP packet.
pub fn parse(data: &[u8]) -> Option<Packet<'_>> {
    let mut len = data.len();
    if len < HEADER_LEN || data[0] >> 6 != 2 {
        return None;
    }
    let mut offset = HEADER_LEN + 4 * usize::from(data[0] & 0x0F); // CSRC list
    if data[0] & 0x10 != 0 {
        // header extension
        if len < offset + 4 {
            return None;
        }
        offset += 4 + 4 * usize::from(be16(&data[offset + 2..]));
    }
    if len < offset {
        return None;
    }
    if data[0] & 0x20 != 0 {
        // padding: last byte holds its length
        let pad = usize::from(data[len - 1]);
        if pad == 0 || pad > len - offset {
            return None;
        }
        len -= pad;
    }
    Some(Packet {
        payload: &data[offset..len],
        timestamp: be32(&data[4..]),
        ssrc: be32(&data[8..]),
        seq: be16(&data[2..]),
        payload_type: data[1] & 0x7F,
        marker: data[1] & 0x80 != 0,
    })
}

/// Sample n of a payload of `bytes` (2: L16, 3: L24) bytes per sample
#[inline]
pub fn sample(payload: &[u8], bytes: usize, n: usize) -> i32 {
    let p = &payload[bytes * n..];
    let mut v = (u32::from(p[0]) << 24) | (u32::from(p[1]) << 16);
    if bytes == 3 {
        v |= u32::from(p[2]) << 8;
    }
    v as i32
}

#[derive(Clone, Copy, Debug, Default)]
pub struct Stream {
    pub ssrc: u32,
    pub seq: u16,
    pub payload_type: u8,
    /// Per sample: 2 (L16) or 3 (L24)
    pub bytes: u8,
}

impl Stream {
    /// Writes HEADER_LEN bytes. Increments seq.
    pub fn header(&mut self, dst: &mut [u8], timestamp: u32) {
        dst[0] = 0x80; // version 2, nothing optional
        dst[1] = self.payload_type & 0x7F;
        dst[2..4].copy_from_slice(&self.seq.to_be_bytes());
        dst[4..8].copy_from_slice(&timestamp.to_be_bytes());
        dst[8..12].copy_from_slice(&self.ssrc.to_be_bytes());
        self.seq = self.seq.wrapping_add(1);
    }

    /// Writes the header and the samples, rounded to the payload resolution,
    /// returns the length of the packet. Increments seq.
    pub fn build(&mut self, dst: &mut [u8], timestamp: u32, pcm: &[i32]) -> usize {
        self.header(dst, timestamp);
        let bytes = if self.bytes == 3 { 3 } else { 2 };
        let half = 1i64 << (31 - 8 * bytes); // rounding
        for (s, p) in pcm.iter().zip(dst[HEADER_LEN..].chunks_exact_mut(bytes)) {
            let r = i64::from(*s) + half;
            let v = (if r > i64::from(i32::MAX) { i64::from(i32::MAX) } else { r }) as u32;
            p[0] = (v >> 24) as u8;
            p[1] = (v >> 16) as u8;
            if bytes == 3 {
                p[2] = (v >> 8) as u8;
            }
        }
        HEADER_LEN + bytes * pcm.len()
    }
}
