//! The packed parts of a file (F section 1): zstd in base64, with a stated size and sum.

use crate::{Code, Problem, limits};
use serde_json::Value;
use sha2::{Digest, Sha256};
use std::io::Read;

/// Unpacks `block.data` into at most `size` bytes. `code` is what a broken block is called at this place.
pub fn unpack(block: &Value, at: &str, size: usize, code: Code) -> Result<Vec<u8>, Problem> {
    let text = |name: &str| block.get(name).and_then(Value::as_str).unwrap_or("");
    let bad = |field: &str, text: String| Problem::new(code, format!("{at}{field}"), text);
    let not_zstd = |e: std::io::Error| bad("/data", format!("can't be unpacked as zstd with a window up to 8 MiB: {e}"));

    let packed = base64(text("data")).ok_or_else(|| bad("/data", "isn't base64 with padding and without line breaks".into()))?;
    let mut decoder = zstd::stream::read::Decoder::with_buffer(packed.as_slice()).map_err(not_zstd)?.single_frame();
    decoder.window_log_max(limits::WINDOW_LOG).map_err(not_zstd)?;
    let mut raw = Vec::with_capacity(size + 1);
    decoder.by_ref().take(size as u64 + 1).read_to_end(&mut raw).map_err(not_zstd)?;
    if raw.len() != size {
        let how = if raw.len() > size { "more" } else { "fewer" };
        return Err(bad("/size", format!("the block unpacks to {how} than the stated {size} bytes")));
    }
    if !decoder.finish().is_empty() {
        return Err(bad("/data", "bytes follow after the zstd frame".into()));
    }
    if crate::hex(&Sha256::digest(&raw)) != text("sha256") {
        let at = format!("{at}/sha256");
        return Err(Problem::new(Code::WrongHash, at, "isn't the SHA-256 of the unpacked block"));
    }
    Ok(raw)
}

fn base64(text: &str) -> Option<Vec<u8>> {
    if !text.len().is_multiple_of(4) {
        return None;
    }
    let digits = text.strip_suffix("==").or_else(|| text.strip_suffix('=')).unwrap_or(text).as_bytes();
    let mut out = Vec::with_capacity(text.len() / 4 * 3);
    for chunk in digits.chunks(4) {
        let mut bits = 0u32;
        for &b in chunk {
            let six = match b {
                b'A'..=b'Z' => b - b'A',
                b'a'..=b'z' => b - b'a' + 26,
                b'0'..=b'9' => b - b'0' + 52,
                b'+' => 62,
                b'/' => 63,
                _ => return None,
            };
            bits = bits << 6 | u32::from(six);
        }
        bits <<= 6 * (4 - chunk.len());
        out.extend_from_slice(&bits.to_be_bytes()[1..chunk.len()]);
    }
    Some(out)
}
