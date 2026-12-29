//! AAudio, the few ntdll calls and libc. Unit tests replace the first two with fakes.

use core::ffi::c_void;

pub enum AAudioStream {}
pub enum Builder {}

pub const OK: i32 = 0;
pub const DISCONNECTED: i32 = -899;
pub const NO_SERVICE: i32 = -881;

extern "C" {
    pub fn calloc(n: usize, size: usize) -> *mut c_void;
    pub fn free(p: *mut c_void);
    #[allow(dead_code)] // only the panic handler, which tests replace
    pub fn abort() -> !;
    pub fn write(fd: i32, data: *const u8, size: usize) -> isize;
    pub fn pthread_mutex_lock(m: *mut Mutex) -> i32;
    pub fn pthread_mutex_unlock(m: *mut Mutex) -> i32;
    pub fn pthread_mutex_destroy(m: *mut Mutex) -> i32;
}

/// `pthread_mutex_t` on 64-bit Bionic and glibc: 40 bytes, all zero when unlocked.
#[repr(C)]
pub struct Mutex([u64; 5]);

#[cfg(not(test))]
pub use real::*;

#[cfg(not(test))]
mod real {
    use super::*;
    use core::ffi::c_char;

    extern "C" {
        pub fn AAudio_createStreamBuilder(builder: *mut *mut Builder) -> i32;
        pub fn AAudioStreamBuilder_setDirection(b: *mut Builder, value: i32);
        pub fn AAudioStreamBuilder_setPerformanceMode(b: *mut Builder, value: i32);
        pub fn AAudioStreamBuilder_setSharingMode(b: *mut Builder, value: i32);
        pub fn AAudioStreamBuilder_setSampleRate(b: *mut Builder, value: i32);
        pub fn AAudioStreamBuilder_setChannelCount(b: *mut Builder, value: i32);
        pub fn AAudioStreamBuilder_setFormat(b: *mut Builder, value: i32);
        pub fn AAudioStreamBuilder_setUsage(b: *mut Builder, value: i32);
        pub fn AAudioStreamBuilder_openStream(b: *mut Builder, stream: *mut *mut AAudioStream) -> i32;
        pub fn AAudioStreamBuilder_delete(b: *mut Builder) -> i32;
        pub fn AAudioStream_close(s: *mut AAudioStream) -> i32;
        pub fn AAudioStream_requestStart(s: *mut AAudioStream) -> i32;
        pub fn AAudioStream_requestPause(s: *mut AAudioStream) -> i32;
        pub fn AAudioStream_requestFlush(s: *mut AAudioStream) -> i32;
        pub fn AAudioStream_requestStop(s: *mut AAudioStream) -> i32;
        pub fn AAudioStream_getFramesPerBurst(s: *mut AAudioStream) -> i32;
        pub fn AAudioStream_setBufferSizeInFrames(s: *mut AAudioStream, frames: i32) -> i32;
        pub fn AAudioStream_getBufferSizeInFrames(s: *mut AAudioStream) -> i32;
        pub fn AAudioStream_getFramesRead(s: *mut AAudioStream) -> i64;
        pub fn AAudioStream_getFramesWritten(s: *mut AAudioStream) -> i64;
        pub fn AAudioStream_write(s: *mut AAudioStream, data: *const c_void, frames: i32, timeout_ns: i64) -> i32;
        pub fn AAudioStream_read(s: *mut AAudioStream, data: *mut c_void, frames: i32, timeout_ns: i64) -> i32;
        pub fn AAudio_convertResultToText(result: i32) -> *const c_char;
    }

    // Wine's Unix side keeps the Windows calling convention for Nt* on x86_64.
    macro_rules! nt {
        ($($decl:tt)*) => {
            #[cfg(target_arch = "x86_64")]
            extern "win64" { $($decl)* }
            #[cfg(not(target_arch = "x86_64"))]
            extern "C" { $($decl)* }
        };
    }

    nt! {
        pub fn NtSetEvent(event: usize, previous: *mut i32) -> i32;
        pub fn NtClose(handle: usize) -> i32;
        pub fn NtWaitForSingleObject(handle: usize, alertable: u8, timeout: *const i64) -> i32;
        pub fn NtDelayExecution(alertable: u8, delay: *const i64) -> i32;
        pub fn NtQueryPerformanceCounter(counter: *mut i64, frequency: *mut i64) -> i32;
        pub fn NtQuerySystemInformation(class: i32, info: *mut c_void, size: u32, returned: *mut u32) -> i32;
        pub fn NtAllocateVirtualMemory(process: isize, base: *mut *mut u8, zero_bits: usize, size: *mut usize,
                                       kind: u32, protect: u32) -> i32;
        pub fn NtFreeVirtualMemory(process: isize, base: *mut *mut u8, size: *mut usize, kind: u32) -> i32;
    }
}

#[cfg(test)]
pub use crate::fake::*;
