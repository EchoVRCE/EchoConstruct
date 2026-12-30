//! The two functions of client_script.h, the only place with raw pointers from outside.
#![allow(unsafe_code)]

use std::ffi::c_char;
use std::panic::{AssertUnwindSafe, catch_unwind};
use std::slice;

use crate::check::Limits;
use crate::program::{Checked, Header};

#[repr(C)]
#[derive(Clone, Copy)]
pub struct HostLimits {
    pub platform: u32,
    pub unused: u32,
    pub script_memory_max: u64,
    pub map_memory_left: u64,
}

/// # Safety
/// `bytes` leads to `size` bytes, `limits` to its struct, `why` to `why_size` bytes that may be written.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn client_script_open(
    bytes: *const u8,
    size: u64,
    limits: *const HostLimits,
    why: *mut c_char,
    why_size: u32,
) -> *const Header {
    if bytes.is_null() || limits.is_null() {
        return std::ptr::null();
    }
    // The file is refused by its size before any of it is looked at.
    let length = usize::try_from(size).unwrap_or(usize::MAX).min(crate::read::FILE_BYTES + 1);
    // SAFETY: the caller's promise; `length` is at most `size`.
    let (file, limits) = unsafe { (slice::from_raw_parts(bytes, length), *limits) };
    let limits = Limits {
        platform: if limits.platform == 0 { 1 } else { 2 },
        memory: limits.script_memory_max.min(limits.map_memory_left),
    };
    let opened = catch_unwind(AssertUnwindSafe(|| crate::open(file, &limits).map_err(|e| e.to_string())));
    let refusal = match opened {
        Ok(Ok(checked)) => return Box::into_raw(Box::new(checked)).cast_const().cast(),
        Ok(Err(refusal)) => refusal,
        Err(_) => "The script program can't be checked.".to_string(),
    };
    if !why.is_null() && why_size > 0 {
        // SAFETY: the caller's promise.
        let room = unsafe { slice::from_raw_parts_mut(why.cast::<u8>(), why_size as usize) };
        room.fill(0);
        let most = room.len() - 1;
        for (to, from) in room.iter_mut().take(most).zip(refusal.bytes()) {
            *to = from;
        }
    }
    std::ptr::null()
}

/// # Safety
/// `program` is null or came from `client_script_open` and isn't used again.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn client_script_close(program: *const Header) {
    if !program.is_null() {
        // SAFETY: the header is the first field of a `Checked` that `client_script_open` boxed.
        drop(unsafe { Box::from_raw(program.cast_mut().cast::<Checked>()) });
    }
}
