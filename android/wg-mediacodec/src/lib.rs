//! winegstreamer's Unix side for Android: H.264 and AAC decoding through the NDK's MediaCodec, without GStreamer.
//! Only the transforms are implemented; parsers and muxers report that they are not available.
//! 32-bit Windows programs get no decoder yet.

#![cfg_attr(not(test), no_std)]

extern crate alloc;

#[macro_use]
mod runtime;
mod audio;
mod ffi;
mod transform;
mod video;

use alloc::boxed::Box;
use alloc::vec::Vec;
use core::ffi::c_void;

use audio::Wave;
use ffi::*;
use runtime::Mutex;
use transform::{Kind, Transform};
use video::{Geometry, Layout};

type Status = i32;
type UnixCall = unsafe extern "C" fn(*mut c_void) -> Status;

const SUCCESS: Status = 0;
const UNSUCCESSFUL: Status = 0xC0000001u32 as i32;
const NOT_IMPLEMENTED: Status = 0xC0000002u32 as i32;
const BUFFER_TOO_SMALL: Status = 0xC0000023u32 as i32;
const NOT_SUPPORTED: Status = 0xC00000BBu32 as i32;

const fn fourcc(code: &[u8; 4]) -> u32 {
    u32::from_le_bytes(*code)
}

const fn base_guid(data1: u32) -> Guid {
    Guid { data1, data2: 0, data3: 0x10, data4: [0x80, 0, 0, 0xaa, 0, 0x38, 0x9b, 0x71] }
}

const VIDEO: Guid = base_guid(fourcc(b"vids"));
const AUDIO: Guid = base_guid(fourcc(b"auds"));
const H264: Guid = base_guid(fourcc(b"H264"));
const H264_ES: Guid = Guid { data1: 0x3f40f4f0, data2: 0x5622, data3: 0x4ff8,
                             data4: [0xb6, 0xd8, 0xa1, 0x7a, 0x58, 0x4b, 0xee, 0x5e] };

fn layout_of(subtype: &Guid) -> Option<Layout> {
    if *subtype == base_guid(fourcc(b"NV12")) {
        Some(Layout::Nv12)
    } else if *subtype == base_guid(fourcc(b"I420")) || *subtype == base_guid(fourcc(b"IYUV")) {
        Some(Layout::I420)
    } else if *subtype == base_guid(fourcc(b"YV12")) {
        Some(Layout::Yv12)
    } else {
        None
    }
}

/// # Safety
/// `t` must describe `format_size` readable bytes.
unsafe fn bytes<'a>(t: &MediaType) -> &'a [u8] {
    if t.format.is_null() { &[] } else { core::slice::from_raw_parts(t.format, t.format_size as usize) }
}

/// # Safety
/// As for `bytes`.
unsafe fn video_format(t: &MediaType) -> Option<(VideoFormat, &[u8])> {
    let data = bytes(t);
    if data.len() < core::mem::size_of::<VideoFormat>() {
        return None;
    }
    let format = core::ptr::read_unaligned(data.as_ptr().cast::<VideoFormat>());
    Some((format, &data[core::mem::size_of::<VideoFormat>()..]))
}

unsafe fn new_transform(p: &CreateParams) -> Option<Transform> {
    if p.input_type.major == VIDEO && p.output_type.major == VIDEO {
        let (input, extra) = video_format(&p.input_type)?;
        let (output, _) = video_format(&p.output_type)?;
        if input.subtype != H264 && input.subtype != H264_ES {
            return None;
        }
        let layout = layout_of(&output.subtype)?;
        let size = if input.info.width != 0 { &input.info } else { &output.info };
        let (width, height) = match (size.width, size.height) {
            (0, _) | (_, 0) => (1920, 1080),
            known => known,
        };
        let geometry = Geometry::new(width, height, p.attrs.output_plane_align);
        // parameter sets given with the type, in start code form
        let config = if extra.starts_with(&[0, 0, 0, 1]) || extra.starts_with(&[0, 0, 1]) {
            extra.to_vec()
        } else {
            Vec::new()
        };
        let kind = Kind::Video { layout, geometry, fps: input.info.fps, subtype: output.subtype };
        return Some(Transform::new(kind, p.attrs, config));
    }
    if p.input_type.major == AUDIO && p.output_type.major == AUDIO {
        let input = Wave::parse(bytes(&p.input_type))?;
        let output = Wave::parse(bytes(&p.output_type))?;
        if !input.is_aac() || !output.is_pcm() {
            return None;
        }
        return Some(Transform::new(Kind::Audio { input, output }, p.attrs, Vec::new()));
    }
    None
}

/// # Safety
/// `handle` must come from `transform_create` and not have been destroyed.
unsafe fn with<R>(handle: u64, f: impl FnOnce(&mut Transform) -> R) -> R {
    let lock = &*(handle as usize as *const Mutex<Transform>);
    lock.with(f)
}

unsafe extern "C" fn init(_: *mut c_void) -> Status {
    SUCCESS
}

unsafe extern "C" fn unavailable(_: *mut c_void) -> Status {
    NOT_IMPLEMENTED
}

unsafe extern "C" fn transform_create(args: *mut c_void) -> Status {
    let p = &mut *args.cast::<CreateParams>();
    match new_transform(p) {
        Some(t) => {
            p.transform = Box::into_raw(Box::new(Mutex::new(t))) as usize as u64;
            SUCCESS
        }
        None => NOT_SUPPORTED,
    }
}

unsafe extern "C" fn transform_destroy(args: *mut c_void) -> Status {
    let handle = *args.cast::<u64>();
    if handle != 0 {
        drop(Box::from_raw(handle as usize as *mut Mutex<Transform>));
    }
    SUCCESS
}

unsafe extern "C" fn transform_get_output_type(args: *mut c_void) -> Status {
    let p = &mut *args.cast::<TypeParams>();
    with(p.transform, |t| {
        let (major, data) = match &t.kind {
            Kind::Video { geometry, fps, subtype, .. } => {
                let visible = Area { x: 0, y: 0, cx: geometry.visible_width as i32, cy: geometry.visible_height as i32 };
                let mut format = VideoFormat {
                    size: core::mem::size_of::<VideoFormat>() as u32,
                    subtype: *subtype,
                    ..Default::default()
                };
                format.info.width = geometry.width;
                format.info.height = geometry.height;
                format.info.pixel_aspect = Ratio { num: 1, den: 1 };
                format.info.fps = *fps;
                format.info.geometric = visible;
                format.info.minimum_display = visible;
                format.info.pan_scan = visible;
                // SAFETY: a repr(C) value read as bytes
                let data = unsafe {
                    core::slice::from_raw_parts((&format as *const VideoFormat).cast::<u8>(),
                                               core::mem::size_of::<VideoFormat>())
                };
                (VIDEO, data.to_vec())
            }
            Kind::Audio { output, .. } => (AUDIO, output.raw.clone()),
        };
        p.media_type.major = major;
        let capacity = p.media_type.format_size as usize;
        p.media_type.format_size = data.len() as u32;
        if capacity < data.len() || p.media_type.format.is_null() {
            return BUFFER_TOO_SMALL;
        }
        // SAFETY: the caller's buffer holds `capacity` bytes
        unsafe { core::ptr::copy_nonoverlapping(data.as_ptr(), p.media_type.format, data.len()) };
        SUCCESS
    })
}

unsafe extern "C" fn transform_set_output_type(args: *mut c_void) -> Status {
    let p = &*args.cast::<TypeParams>();
    with(p.transform, |t| match &mut t.kind {
        Kind::Video { layout, subtype, .. } => {
            // SAFETY: the caller describes its own buffer
            let Some((format, _)) = (unsafe { video_format(&p.media_type) }) else { return UNSUCCESSFUL };
            let Some(wanted) = layout_of(&format.subtype) else { return NOT_SUPPORTED };
            *layout = wanted;
            *subtype = format.subtype;
            SUCCESS
        }
        Kind::Audio { output, .. } => {
            // SAFETY: as above
            match Wave::parse(unsafe { bytes(&p.media_type) }) {
                Some(wave) if wave.is_pcm() => {
                    *output = wave;
                    SUCCESS
                }
                _ => NOT_SUPPORTED,
            }
        }
    })
}

unsafe extern "C" fn transform_push_data(args: *mut c_void) -> Status {
    let p = &mut *args.cast::<DataParams>();
    let sample = &*p.sample;
    let data: &[u8] = if sample.data == 0 {
        &[]
    } else {
        core::slice::from_raw_parts(sample.data as usize as *const u8, sample.size as usize)
    };
    p.result = with(p.transform, |t| t.push(data, sample));
    SUCCESS
}

unsafe extern "C" fn transform_read_data(args: *mut c_void) -> Status {
    let p = &mut *args.cast::<DataParams>();
    let sample = &mut *p.sample;
    let out: &mut [u8] = if sample.data == 0 {
        &mut []
    } else {
        core::slice::from_raw_parts_mut(sample.data as usize as *mut u8, sample.max_size as usize)
    };
    match with(p.transform, |t| t.read(out, sample)) {
        Ok(result) => {
            p.result = result;
            SUCCESS
        }
        Err(()) => BUFFER_TOO_SMALL,
    }
}

unsafe extern "C" fn transform_get_status(args: *mut c_void) -> Status {
    let p = &mut *args.cast::<StatusParams>();
    p.accepts_input = u32::from(with(p.transform, |t| t.accepts_input()));
    SUCCESS
}

unsafe extern "C" fn transform_drain(args: *mut c_void) -> Status {
    with(*args.cast::<u64>(), |t| t.drain());
    SUCCESS
}

unsafe extern "C" fn transform_flush(args: *mut c_void) -> Status {
    with(*args.cast::<u64>(), |t| t.flush());
    SUCCESS
}

unsafe extern "C" fn ignore(_: *mut c_void) -> Status {
    SUCCESS
}

/// The order of `enum unix_funcs` in dlls/winegstreamer/unixlib.h.
const COUNT: usize = 37;

#[no_mangle]
pub static __wine_unix_call_funcs: [UnixCall; COUNT] = {
    let mut table: [UnixCall; COUNT] = [unavailable; COUNT];
    table[0] = init;
    table[20] = transform_create;
    table[21] = transform_destroy;
    table[22] = transform_get_output_type;
    table[23] = transform_set_output_type;
    table[24] = transform_push_data;
    table[25] = transform_read_data;
    table[26] = transform_get_status;
    table[27] = transform_drain;
    table[28] = transform_flush;
    table[29] = ignore;
    table
};

/// 32-bit callers use other structure layouts; failing `init` keeps winegstreamer unavailable to them.
#[no_mangle]
pub static __wine_unix_call_wow64_funcs: [UnixCall; COUNT] = [unavailable; COUNT];
