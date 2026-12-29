//! What the standard library used to provide, on top of libc: a mutex, logging, and (outside unit
//! tests) the allocator and the panic handler. Leaving `std` out keeps the module small.

use core::cell::UnsafeCell;
use core::fmt::{self, Write};

extern "C" {
    fn write(fd: i32, data: *const u8, size: usize) -> isize;
    fn pthread_mutex_lock(mutex: *mut [u64; 5]) -> i32;
    fn pthread_mutex_unlock(mutex: *mut [u64; 5]) -> i32;
    fn pthread_mutex_destroy(mutex: *mut [u64; 5]) -> i32;
}

/// A `pthread_mutex_t` (40 bytes on 64-bit Bionic and glibc, all zero when unlocked) around a value.
/// It must not move once it has been locked.
pub struct Mutex<T> {
    raw: UnsafeCell<[u64; 5]>,
    value: UnsafeCell<T>,
}

impl<T> Mutex<T> {
    pub fn new(value: T) -> Self {
        Self { raw: UnsafeCell::new([0; 5]), value: UnsafeCell::new(value) }
    }

    pub fn with<R>(&self, f: impl FnOnce(&mut T) -> R) -> R {
        // SAFETY: the value is only reached with the mutex held, and a panic aborts
        unsafe {
            pthread_mutex_lock(self.raw.get());
            let result = f(&mut *self.value.get());
            pthread_mutex_unlock(self.raw.get());
            result
        }
    }
}

impl<T> Drop for Mutex<T> {
    fn drop(&mut self) {
        // SAFETY: owned, so unlocked
        unsafe { pthread_mutex_destroy(self.raw.get()) };
    }
}

/// One log line, cut off when full, written with a single call so that threads do not interleave.
pub struct Line {
    text: [u8; 200],
    len: usize,
}

impl Line {
    pub fn new(args: fmt::Arguments) -> Self {
        let mut line = Self { text: [0; 200], len: 0 };
        let _ = line.write_str("wg-mediacodec: ");
        let _ = line.write_fmt(args);
        line.text[line.len] = b'\n';
        line.len += 1;
        line
    }

    #[cfg(test)]
    fn bytes(&self) -> &[u8] {
        &self.text[..self.len]
    }

    pub fn print(&self) {
        // SAFETY: a valid slice to stderr
        unsafe { write(2, self.text.as_ptr(), self.len) };
    }
}

impl Write for Line {
    fn write_str(&mut self, s: &str) -> fmt::Result {
        // the last byte is kept for the newline
        let n = s.len().min(self.text.len() - 1 - self.len);
        self.text[self.len..self.len + n].copy_from_slice(&s.as_bytes()[..n]);
        self.len += n;
        Ok(())
    }
}

macro_rules! log {
    ($($arg:tt)*) => { $crate::runtime::Line::new(format_args!($($arg)*)).print() };
}

#[cfg(not(test))]
mod freestanding {
    use core::alloc::{GlobalAlloc, Layout};
    use core::ffi::c_void;

    extern "C" {
        fn malloc(size: usize) -> *mut c_void;
        fn posix_memalign(out: *mut *mut c_void, align: usize, size: usize) -> i32;
        fn free(block: *mut c_void);
        fn abort() -> !;
    }

    struct Libc;

    // SAFETY: blocks come from libc with the requested alignment and go back to it
    unsafe impl GlobalAlloc for Libc {
        unsafe fn alloc(&self, layout: Layout) -> *mut u8 {
            if layout.align() <= 16 && layout.align() <= layout.size() {
                return malloc(layout.size()).cast();
            }
            let mut block = core::ptr::null_mut();
            if posix_memalign(&mut block, layout.align().max(8), layout.size()) != 0 {
                return core::ptr::null_mut();
            }
            block.cast()
        }

        unsafe fn dealloc(&self, block: *mut u8, _: Layout) {
            free(block.cast());
        }
    }

    #[global_allocator]
    static ALLOCATOR: Libc = Libc;

    #[panic_handler]
    fn panic(_: &core::panic::PanicInfo) -> ! {
        // SAFETY: nothing to unwind
        unsafe { abort() }
    }

    /// The prebuilt `alloc` crate refers to it. It is never called, because panics abort.
    #[no_mangle]
    extern "C" fn rust_eh_personality() {}
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn a_long_log_line_is_cut_and_still_ends() {
        let line = Line::new(format_args!("{:500}", 1));
        assert_eq!(line.bytes().len(), 200);
        assert!(line.bytes().starts_with(b"wg-mediacodec: "));
        assert!(line.bytes().ends_with(b"\n"));
    }

    #[test]
    fn mutex_keeps_the_value() {
        let value = Mutex::new(1);
        value.with(|v| *v += 1);
        assert_eq!(value.with(|v| *v), 2);
    }
}
