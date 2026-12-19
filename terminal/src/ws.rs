//! The bits of RFC 6455 the Muse terminal needs, hand-rolled so the crate has
//! zero dependencies and builds offline.

use std::io::{self, Read, Write};

pub const OP_TEXT: u8 = 1;
pub const OP_BIN: u8 = 2;
pub const OP_CLOSE: u8 = 8;
pub const OP_PING: u8 = 9;
pub const OP_PONG: u8 = 10;

/// 8 MiB, same cap the Python server passed to websockets as max_size.
pub const MAX_FRAME: u64 = 8 * 1024 * 1024;

pub fn sha1(data: &[u8]) -> [u8; 20] {
    let mut h: [u32; 5] = [0x67452301, 0xEFCDAB89, 0x98BADCFE, 0x10325476, 0xC3D2E1F0];
    let bitlen = (data.len() as u64) * 8;
    let mut msg = data.to_vec();
    msg.push(0x80);
    while msg.len() % 64 != 56 {
        msg.push(0);
    }
    msg.extend_from_slice(&bitlen.to_be_bytes());
    for chunk in msg.chunks(64) {
        let mut w = [0u32; 80];
        for i in 0..16 {
            w[i] = u32::from_be_bytes([chunk[4 * i], chunk[4 * i + 1], chunk[4 * i + 2], chunk[4 * i + 3]]);
        }
        for i in 16..80 {
            w[i] = (w[i - 3] ^ w[i - 8] ^ w[i - 14] ^ w[i - 16]).rotate_left(1);
        }
        let (mut a, mut b, mut c, mut d, mut e) = (h[0], h[1], h[2], h[3], h[4]);
        for (i, wi) in w.iter().enumerate() {
            let (f, k) = match i {
                0..=19 => ((b & c) | ((!b) & d), 0x5A827999u32),
                20..=39 => (b ^ c ^ d, 0x6ED9EBA1u32),
                40..=59 => ((b & c) | (b & d) | (c & d), 0x8F1BBCDCu32),
                _ => (b ^ c ^ d, 0xCA62C1D6u32),
            };
            let temp = a
                .rotate_left(5)
                .wrapping_add(f)
                .wrapping_add(e)
                .wrapping_add(k)
                .wrapping_add(*wi);
            e = d;
            d = c;
            c = b.rotate_left(30);
            b = a;
            a = temp;
        }
        h[0] = h[0].wrapping_add(a);
        h[1] = h[1].wrapping_add(b);
        h[2] = h[2].wrapping_add(c);
        h[3] = h[3].wrapping_add(d);
        h[4] = h[4].wrapping_add(e);
    }
    let mut out = [0u8; 20];
    for (i, v) in h.iter().enumerate() {
        out[4 * i..4 * i + 4].copy_from_slice(&v.to_be_bytes());
    }
    out
}

pub fn b64encode(data: &[u8]) -> String {
    const T: &[u8; 64] = b"ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    let mut out = String::with_capacity((data.len() + 2) / 3 * 4);
    let mut i = 0;
    while i + 3 <= data.len() {
        let v = ((data[i] as u32) << 16) | ((data[i + 1] as u32) << 8) | data[i + 2] as u32;
        out.push(T[((v >> 18) & 63) as usize] as char);
        out.push(T[((v >> 12) & 63) as usize] as char);
        out.push(T[((v >> 6) & 63) as usize] as char);
        out.push(T[(v & 63) as usize] as char);
        i += 3;
    }
    match data.len() - i {
        1 => {
            let v = (data[i] as u32) << 16;
            out.push(T[((v >> 18) & 63) as usize] as char);
            out.push(T[((v >> 12) & 63) as usize] as char);
            out.push('=');
            out.push('=');
        }
        2 => {
            let v = ((data[i] as u32) << 16) | ((data[i + 1] as u32) << 8);
            out.push(T[((v >> 18) & 63) as usize] as char);
            out.push(T[((v >> 12) & 63) as usize] as char);
            out.push(T[((v >> 6) & 63) as usize] as char);
            out.push('=');
        }
        _ => {}
    }
    out
}

/// Sec-WebSocket-Accept = base64(SHA1(key + the RFC 6455 GUID)).
pub fn accept_key(key: &str) -> String {
    let guid = "258EAFA5-E914-47DA-95CA-C5AB0DC85B11";
    let mut buf = Vec::with_capacity(key.len() + guid.len());
    buf.extend_from_slice(key.as_bytes());
    buf.extend_from_slice(guid.as_bytes());
    b64encode(&sha1(&buf))
}

pub enum Msg {
    Text(String),
    Binary(Vec<u8>),
    Close,
    Ping(Vec<u8>),
    Pong(Vec<u8>),
}

/// Reads one complete data message (reassembling fragments). Control frames
/// are returned as-is; if one arrives in the middle of a fragmented message
/// this bails out rather than silently dropping the partial payload -- the
/// only client here is our own page, which never fragments interleaved.
pub fn read_msg<R: Read>(r: &mut R) -> io::Result<Msg> {
    let mut acc: Option<(u8, Vec<u8>)> = None;
    loop {
        let mut hdr = [0u8; 2];
        r.read_exact(&mut hdr)?;
        let fin = hdr[0] & 0x80 != 0;
        let opcode = hdr[0] & 0x0f;
        let masked = hdr[1] & 0x80 != 0;
        let mut len = (hdr[1] & 0x7f) as u64;
        if len == 126 {
            let mut b = [0u8; 2];
            r.read_exact(&mut b)?;
            len = u16::from_be_bytes(b) as u64;
        } else if len == 127 {
            let mut b = [0u8; 8];
            r.read_exact(&mut b)?;
            len = u64::from_be_bytes(b);
        }
        if len > MAX_FRAME {
            return Err(io::Error::new(io::ErrorKind::InvalidData, "frame too large"));
        }
        let mut mask = [0u8; 4];
        if masked {
            r.read_exact(&mut mask)?;
        }
        let mut payload = vec![0u8; len as usize];
        if len > 0 {
            r.read_exact(&mut payload)?;
        }
        if masked {
            for (i, b) in payload.iter_mut().enumerate() {
                *b ^= mask[i % 4];
            }
        }
        match opcode {
            0x0 => match acc.as_mut() {
                Some((_op, buf)) => {
                    buf.extend_from_slice(&payload);
                    if buf.len() as u64 > MAX_FRAME {
                        return Err(io::Error::new(io::ErrorKind::InvalidData, "message too large"));
                    }
                    if fin {
                        let (op, buf) = acc.take().unwrap();
                        return Ok(if op == OP_TEXT {
                            Msg::Text(String::from_utf8_lossy(&buf).into_owned())
                        } else {
                            Msg::Binary(buf)
                        });
                    }
                }
                None => return Err(io::Error::new(io::ErrorKind::InvalidData, "stray continuation")),
            },
            OP_CLOSE => return Ok(Msg::Close),
            OP_PING => return Ok(Msg::Ping(payload)),
            OP_PONG => return Ok(Msg::Pong(payload)),
            OP_TEXT | OP_BIN => {
                if acc.is_some() {
                    return Err(io::Error::new(io::ErrorKind::InvalidData, "new message inside fragment"));
                }
                if fin {
                    return Ok(if opcode == OP_TEXT {
                        Msg::Text(String::from_utf8_lossy(&payload).into_owned())
                    } else {
                        Msg::Binary(payload)
                    });
                }
                acc = Some((opcode, payload));
            }
            _ => return Err(io::Error::new(io::ErrorKind::InvalidData, "unknown opcode")),
        }
    }
}

/// Server -> client frame (unmasked, FIN set).
pub fn write_frame<W: Write>(w: &mut W, opcode: u8, payload: &[u8]) -> io::Result<()> {
    let mut hdr = Vec::with_capacity(10);
    hdr.push(0x80 | (opcode & 0x0f));
    let len = payload.len();
    if len < 126 {
        hdr.push(len as u8);
    } else if len <= 0xffff {
        hdr.push(126);
        hdr.extend_from_slice(&(len as u16).to_be_bytes());
    } else {
        hdr.push(127);
        hdr.extend_from_slice(&(len as u64).to_be_bytes());
    }
    w.write_all(&hdr)?;
    w.write_all(payload)?;
    w.flush()
}

/// Client -> server frame (masked; RFC 6455 requires it from the client side).
/// Only the test binary needs this.
pub fn write_masked_frame<W: Write>(w: &mut W, opcode: u8, payload: &[u8], mask: [u8; 4]) -> io::Result<()> {
    let mut out = Vec::with_capacity(payload.len() + 14);
    out.push(0x80 | (opcode & 0x0f));
    let len = payload.len();
    if len < 126 {
        out.push(0x80 | len as u8);
    } else if len <= 0xffff {
        out.push(0x80 | 126);
        out.extend_from_slice(&(len as u16).to_be_bytes());
    } else {
        out.push(0x80 | 127);
        out.extend_from_slice(&(len as u64).to_be_bytes());
    }
    out.extend_from_slice(&mask);
    for (i, b) in payload.iter().enumerate() {
        out.push(b ^ mask[i % 4]);
    }
    w.write_all(&out)?;
    w.flush()
}
