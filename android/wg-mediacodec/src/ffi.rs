//! The NDK media calls and the parts of winegstreamer's unixlib.h that are used.

use core::ffi::{c_char, c_void};

pub enum AMediaCodec {}
pub enum AMediaFormat {}

#[repr(C)]
#[derive(Default)]
pub struct BufferInfo {
    pub offset: i32,
    pub size: i32,
    pub pts_us: i64,
    pub flags: u32,
}

extern "C" {
    fn dlopen(name: *const c_char, flags: i32) -> *mut c_void;
    fn dlsym(handle: *mut c_void, name: *const c_char) -> *mut c_void;
    fn pthread_once(once: *mut i32, run: extern "C" fn()) -> i32;
}

/// Codecs answer over binder. An app process has threads listening already; a Wine process has to start one.
/// Looked up at run time because not every system exports it to apps.
pub fn start_binder_threads() {
    static mut ONCE: i32 = 0; // PTHREAD_ONCE_INIT
    // SAFETY: only pthread_once touches the control variable
    unsafe { pthread_once(core::ptr::addr_of_mut!(ONCE), find_and_start) };
}

extern "C" fn find_and_start() {
    // SAFETY: the symbol has the signature `void ABinderProcess_startThreadPool(void)`
    unsafe {
        let library = dlopen(c"libbinder_ndk.so".as_ptr(), 2);
        let symbol = if library.is_null() {
            core::ptr::null_mut()
        } else {
            dlsym(library, c"ABinderProcess_startThreadPool".as_ptr())
        };
        if symbol.is_null() {
            log!("no binder thread pool available");
        } else {
            let start: unsafe extern "C" fn() = core::mem::transmute(symbol);
            start();
        }
    }
}

extern "C" {
    pub fn AMediaCodec_createDecoderByType(mime: *const c_char) -> *mut AMediaCodec;
    pub fn AMediaCodec_configure(c: *mut AMediaCodec, f: *const AMediaFormat, surface: *mut c_void,
                                 crypto: *mut c_void, flags: u32) -> i32;
    pub fn AMediaCodec_start(c: *mut AMediaCodec) -> i32;
    pub fn AMediaCodec_stop(c: *mut AMediaCodec) -> i32;
    pub fn AMediaCodec_flush(c: *mut AMediaCodec) -> i32;
    pub fn AMediaCodec_delete(c: *mut AMediaCodec) -> i32;
    pub fn AMediaCodec_dequeueInputBuffer(c: *mut AMediaCodec, timeout_us: i64) -> isize;
    pub fn AMediaCodec_getInputBuffer(c: *mut AMediaCodec, idx: usize, size: *mut usize) -> *mut u8;
    pub fn AMediaCodec_queueInputBuffer(c: *mut AMediaCodec, idx: usize, offset: isize, size: usize,
                                        pts_us: u64, flags: u32) -> i32;
    pub fn AMediaCodec_dequeueOutputBuffer(c: *mut AMediaCodec, info: *mut BufferInfo, timeout_us: i64) -> isize;
    pub fn AMediaCodec_getOutputBuffer(c: *mut AMediaCodec, idx: usize, size: *mut usize) -> *mut u8;
    pub fn AMediaCodec_releaseOutputBuffer(c: *mut AMediaCodec, idx: usize, render: bool) -> i32;
    pub fn AMediaCodec_getOutputFormat(c: *mut AMediaCodec) -> *mut AMediaFormat;
    pub fn AMediaFormat_new() -> *mut AMediaFormat;
    pub fn AMediaFormat_delete(f: *mut AMediaFormat) -> i32;
    pub fn AMediaFormat_setString(f: *mut AMediaFormat, name: *const c_char, value: *const c_char);
    pub fn AMediaFormat_setInt32(f: *mut AMediaFormat, name: *const c_char, value: i32);
    pub fn AMediaFormat_setBuffer(f: *mut AMediaFormat, name: *const c_char, data: *const c_void, size: usize);
    pub fn AMediaFormat_getInt32(f: *mut AMediaFormat, name: *const c_char, out: *mut i32) -> bool;
}

#[repr(C)]
#[derive(Clone, Copy, Default, PartialEq, Eq)]
pub struct Guid {
    pub data1: u32,
    pub data2: u16,
    pub data3: u16,
    pub data4: [u8; 8],
}

#[repr(C)]
pub struct MediaType {
    pub major: Guid,
    pub format_size: u32,
    pub format: *mut u8,
}

#[repr(C)]
#[derive(Clone, Copy)]
pub struct Attrs {
    pub output_plane_align: u32,
    pub output_plane_stride: u32,
    pub input_queue_length: u32,
    pub allow_format_change: i32,
    pub low_latency: i32,
    pub preserve_timestamps: i32,
}

#[repr(C)]
pub struct Sample {
    pub pts: i64,
    pub duration: u64,
    pub refcount: i32,
    pub flags: u32,
    pub max_size: u32,
    pub size: u32,
    pub stride: u32,
    pub data: u64,
}

#[repr(C)]
pub struct CreateParams {
    pub transform: u64,
    pub input_type: MediaType,
    pub output_type: MediaType,
    pub attrs: Attrs,
}

#[repr(C)]
pub struct DataParams {
    pub transform: u64,
    pub sample: *mut Sample,
    pub result: i32,
}

#[repr(C)]
pub struct TypeParams {
    pub transform: u64,
    pub media_type: MediaType,
}

#[repr(C)]
pub struct StatusParams {
    pub transform: u64,
    pub accepts_input: u32,
}

#[repr(C)]
#[derive(Clone, Copy, Default)]
pub struct Ratio {
    pub num: u32,
    pub den: u32,
}

#[repr(C)]
#[derive(Clone, Copy, Default)]
pub struct Area {
    pub x: u32,
    pub y: u32,
    pub cx: i32,
    pub cy: i32,
}

#[repr(C)]
#[derive(Clone, Copy, Default)]
pub struct VideoInfo {
    pub width: u32,
    pub height: u32,
    pub pixel_aspect: Ratio,
    pub enums: [u32; 6],
    pub fps: Ratio,
    pub nominal_range: u32,
    pub geometric: Area,
    pub minimum_display: Area,
    pub pan_scan: Area,
    pub flags: u64,
}

#[repr(C)]
#[derive(Clone, Copy, Default)]
pub struct VideoFormat {
    pub size: u32,
    pub info: VideoInfo,
    pub subtype: Guid,
    pub compressed: [u64; 3],
    pub surface: [u32; 3],
}

const _: () = assert!(core::mem::size_of::<VideoInfo>() == 112);
const _: () = assert!(core::mem::size_of::<VideoFormat>() == 176);
const _: () = assert!(core::mem::size_of::<Sample>() == 48);
