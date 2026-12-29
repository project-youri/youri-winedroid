//! AAudio and ntdll stand-ins: a device that records what it is given and plays on request.
#![allow(non_snake_case)]

use core::ffi::c_void;
use std::cell::RefCell;

pub use crate::sys::{AAudioStream, Builder};

#[derive(Default)]
pub struct Device {
    pub written: Vec<u8>,
    pub capture: Vec<u8>,
    /// frames the device still takes
    pub room: i32,
    pub played: i64,
    pub align: usize,
    pub closed: u32,
    pub freed: u32,
}

thread_local!(pub static DEVICE: RefCell<Device> = RefCell::default());

pub unsafe fn AAudio_createStreamBuilder(_: *mut *mut Builder) -> i32 { 0 }
pub unsafe fn AAudioStreamBuilder_setDirection(_: *mut Builder, _: i32) {}
pub unsafe fn AAudioStreamBuilder_setPerformanceMode(_: *mut Builder, _: i32) {}
pub unsafe fn AAudioStreamBuilder_setSharingMode(_: *mut Builder, _: i32) {}
pub unsafe fn AAudioStreamBuilder_setSampleRate(_: *mut Builder, _: i32) {}
pub unsafe fn AAudioStreamBuilder_setChannelCount(_: *mut Builder, _: i32) {}
pub unsafe fn AAudioStreamBuilder_setFormat(_: *mut Builder, _: i32) {}
pub unsafe fn AAudioStreamBuilder_setUsage(_: *mut Builder, _: i32) {}
pub unsafe fn AAudioStreamBuilder_openStream(_: *mut Builder, s: *mut *mut AAudioStream) -> i32 {
    *s = 1 as *mut AAudioStream;
    0
}
pub unsafe fn AAudioStreamBuilder_delete(_: *mut Builder) -> i32 { 0 }
pub unsafe fn AAudioStream_close(_: *mut AAudioStream) -> i32 {
    DEVICE.with_borrow_mut(|d| d.closed += 1);
    0
}
pub unsafe fn AAudioStream_requestStart(_: *mut AAudioStream) -> i32 { 0 }
pub unsafe fn AAudioStream_requestPause(_: *mut AAudioStream) -> i32 { 0 }
pub unsafe fn AAudioStream_requestFlush(_: *mut AAudioStream) -> i32 { 0 }
pub unsafe fn AAudioStream_requestStop(_: *mut AAudioStream) -> i32 { 0 }
pub unsafe fn AAudioStream_getFramesPerBurst(_: *mut AAudioStream) -> i32 { 96 }
pub unsafe fn AAudioStream_setBufferSizeInFrames(_: *mut AAudioStream, n: i32) -> i32 { n }
pub unsafe fn AAudioStream_getBufferSizeInFrames(_: *mut AAudioStream) -> i32 { 192 }
pub unsafe fn AAudioStream_getFramesRead(_: *mut AAudioStream) -> i64 { DEVICE.with_borrow(|d| d.played) }
pub unsafe fn AAudioStream_getFramesWritten(_: *mut AAudioStream) -> i64 {
    DEVICE.with_borrow(|d| (d.written.len() / d.align.max(1)) as i64)
}
pub unsafe fn AAudioStream_write(_: *mut AAudioStream, data: *const c_void, frames: i32, _: i64) -> i32 {
    DEVICE.with_borrow_mut(|d| {
        let n = frames.min(d.room);
        d.room -= n;
        d.written.extend_from_slice(std::slice::from_raw_parts(data.cast(), n as usize * d.align));
        n
    })
}
pub unsafe fn AAudioStream_read(_: *mut AAudioStream, data: *mut c_void, frames: i32, _: i64) -> i32 {
    DEVICE.with_borrow_mut(|d| {
        let n = (frames as usize).min(d.capture.len() / d.align);
        std::ptr::copy_nonoverlapping(d.capture.as_ptr(), data.cast(), n * d.align);
        d.capture.drain(..n * d.align);
        n as i32
    })
}

pub unsafe fn NtSetEvent(_: usize, _: *mut i32) -> i32 { 0 }
pub unsafe fn NtClose(_: usize) -> i32 { 0 }
pub unsafe fn NtWaitForSingleObject(_: usize, _: u8, _: *const i64) -> i32 { 0 }
pub unsafe fn NtDelayExecution(_: u8, _: *const i64) -> i32 { 0 }
pub unsafe fn NtQueryPerformanceCounter(counter: *mut i64, frequency: *mut i64) -> i32 {
    (*counter, *frequency) = (1, 10_000_000);
    0
}
pub unsafe fn NtQuerySystemInformation(_: i32, _: *mut c_void, _: u32, _: *mut u32) -> i32 { 0 }
pub unsafe fn NtAllocateVirtualMemory(_: isize, base: *mut *mut u8, _: usize, size: *mut usize,
                                      _: u32, _: u32) -> i32 {
    // the size is kept in front of the block so that it can be freed
    let block = crate::sys::calloc(1, *size + 16).cast::<u8>();
    *base = block.add(16);
    0
}
pub unsafe fn NtFreeVirtualMemory(_: isize, base: *mut *mut u8, _: *mut usize, _: u32) -> i32 {
    crate::sys::free((*base).sub(16).cast());
    DEVICE.with_borrow_mut(|d| d.freed += 1);
    0
}
