use std::slice;

use script_check::program::{Checked, Header};
use script_check::step_list::StepList;
use script_check::{Limits, open_with};

/// Null: refused, and `why` holds a sentence that ends in 0.
///
/// # Safety
/// Each pointer leads to as many bytes as the size after it says.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn open_with_list(
    file: *const u8,
    file_size: usize,
    list: *const u8,
    list_size: usize,
    why: *mut u8,
    why_size: usize,
) -> *const Header {
    // SAFETY: the caller's promise.
    let (file, list, why) = unsafe {
        (slice::from_raw_parts(file, file_size), slice::from_raw_parts(list, list_size), slice::from_raw_parts_mut(why, why_size))
    };
    let limits = Limits { platform: 1, memory: 64 << 20 };
    let opened = StepList::parse(&String::from_utf8_lossy(list))
        .and_then(|list| open_with(file, &limits, &list).map_err(|refused| refused.to_string()));
    match opened {
        Ok(checked) => Box::into_raw(Box::new(checked)).cast_const().cast(),
        Err(sentence) => {
            why.fill(0);
            let most = why_size.saturating_sub(1);
            why.iter_mut().take(most).zip(sentence.bytes()).for_each(|(to, from)| *to = from);
            std::ptr::null()
        }
    }
}

/// # Safety
/// `program` came from `open_with_list` and isn't used again.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn close(program: *const Header) {
    // SAFETY: the header is the first field of a boxed `Checked`.
    drop(unsafe { Box::from_raw(program.cast_mut().cast::<Checked>()) });
}
