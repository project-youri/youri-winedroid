//! One Media Foundation transform on top of one MediaCodec decoder.

use alloc::collections::VecDeque;
use alloc::ffi::CString;
use alloc::vec::Vec;
use core::ffi::CStr;

use crate::audio::{self, Wave};
use crate::ffi::*;
use crate::video::{Frame, Geometry, Layout};

pub const NOT_ACCEPTING: i32 = 0xC00D36B5u32 as i32;
pub const NEED_MORE_INPUT: i32 = 0xC00D6D72u32 as i32;
pub const STREAM_CHANGE: i32 = 0xC00D6D61u32 as i32;

const FLAG_CODEC_CONFIG: u32 = 2;
const FLAG_END: u32 = 4;
const TRY_AGAIN: isize = -1;
const FORMAT_CHANGED: isize = -2;
const BUFFERS_CHANGED: isize = -3;

const HAS_PTS: u32 = 2;
const HAS_DURATION: u32 = 4;
const PRESERVE_TIMESTAMPS: u32 = 0x20;

/// Decoded pictures kept waiting; each is a few megabytes.
const MAX_FRAMES: usize = 3;
const MAX_PCM: usize = 1 << 20;

struct Input {
    data: Vec<u8>,
    pts: i64,
    duration: u64,
    flags: u32,
}

pub enum Kind {
    Video { layout: Layout, geometry: Geometry, fps: Ratio, subtype: Guid },
    Audio { input: Wave, output: Wave },
}

struct Codec(*mut AMediaCodec);

impl Drop for Codec {
    fn drop(&mut self) {
        // SAFETY: the pointer came from createDecoderByType and is deleted once
        unsafe {
            AMediaCodec_stop(self.0);
            AMediaCodec_delete(self.0);
        }
    }
}

#[derive(Default)]
struct Picture {
    color: i32,
    width: usize,
    height: usize,
    stride: usize,
    slice_height: usize,
    left: usize,
    top: usize,
    channels: usize,
}

pub struct Transform {
    pub kind: Kind,
    attrs: Attrs,
    codec: Option<Codec>,
    broken: bool,
    pending: VecDeque<Input>,
    frames: VecDeque<Frame>,
    /// the buffer of the last picture read, for the next one: a new block of megabytes per picture is costly
    spare: Vec<u8>,
    pcm: VecDeque<u8>,
    pcm_pts: i64,
    times: VecDeque<(i64, i64, u64)>,
    picture: Picture,
    draining: bool,
    end_sent: bool,
    ended: bool,
    config: Vec<u8>,
    announced: bool,
}

fn key(name: &str) -> CString {
    CString::new(name).unwrap_or_default()
}

fn set_int(format: *mut AMediaFormat, name: &str, value: i32) {
    // SAFETY: format is valid and the name is NUL terminated
    unsafe { AMediaFormat_setInt32(format, key(name).as_ptr(), value) }
}

fn get_int(format: *mut AMediaFormat, name: &str, fallback: i32) -> i32 {
    let mut value = 0;
    // SAFETY: as above, value is a valid out pointer
    if unsafe { AMediaFormat_getInt32(format, key(name).as_ptr(), &mut value) } { value } else { fallback }
}

impl Transform {
    pub fn new(kind: Kind, attrs: Attrs, config: Vec<u8>) -> Transform {
        Transform {
            kind, attrs, config, codec: None, broken: false, pending: VecDeque::new(), frames: VecDeque::new(), spare: Vec::new(),
            pcm: VecDeque::new(), pcm_pts: 0, times: VecDeque::new(), picture: Picture::default(),
            draining: false, end_sent: false, ended: false, announced: false,
        }
    }

    /// The decoder is only opened once there is data: Wine creates throw-away transforms to ask what is supported.
    fn open(&mut self) -> bool {
        if self.codec.is_some() {
            return true;
        }
        if self.broken {
            return false;
        }
        let mime: &CStr = match self.kind {
            Kind::Video { .. } => c"video/avc",
            Kind::Audio { .. } => c"audio/mp4a-latm",
        };
        start_binder_threads();
        // SAFETY: plain NDK calls with valid pointers; the format is deleted after configure
        unsafe {
            let codec = AMediaCodec_createDecoderByType(mime.as_ptr());
            if codec.is_null() {
                self.broken = true;
                log!("no decoder for {mime:?}");
                return false;
            }
            let format = AMediaFormat_new();
            AMediaFormat_setString(format, c"mime".as_ptr(), mime.as_ptr());
            match &self.kind {
                Kind::Video { geometry, .. } => {
                    set_int(format, "width", geometry.visible_width as i32);
                    set_int(format, "height", geometry.visible_height as i32);
                    set_int(format, "color-format", 21);
                    set_int(format, "max-input-size", 2 << 20);
                }
                Kind::Audio { input, .. } => {
                    set_int(format, "sample-rate", input.rate as i32);
                    set_int(format, "channel-count", i32::from(input.channels));
                    if input.tag == audio::ADTS_AAC {
                        set_int(format, "is-adts", 1);
                    }
                    let asc = input.codec_config();
                    if !asc.is_empty() {
                        AMediaFormat_setBuffer(format, c"csd-0".as_ptr(), asc.as_ptr().cast(), asc.len());
                    }
                }
            }
            let mut status = AMediaCodec_configure(codec, format, core::ptr::null_mut(), core::ptr::null_mut(), 0);
            AMediaFormat_delete(format);
            if status == 0 {
                status = AMediaCodec_start(codec);
            }
            if status != 0 {
                AMediaCodec_delete(codec);
                self.broken = true;
                log!("{mime:?} did not start, error {status}");
                return false;
            }
            self.codec = Some(Codec(codec));
        }
        log!("{mime:?} decoder started");
        true
    }

    pub fn accepts_input(&self) -> bool {
        self.pending.len() <= self.attrs.input_queue_length as usize
    }

    pub fn push(&mut self, data: &[u8], sample: &Sample) -> i32 {
        if !self.accepts_input() {
            return NOT_ACCEPTING;
        }
        if self.ended || self.end_sent {
            self.restart();
        }
        if !self.config.is_empty() {
            let data = core::mem::take(&mut self.config);
            self.pending.push_back(Input { data, pts: 0, duration: 0, flags: FLAG_CODEC_CONFIG });
        }
        let pts = if sample.flags & HAS_PTS != 0 { sample.pts } else { 0 };
        let duration = if sample.flags & HAS_DURATION != 0 { sample.duration } else { 0 };
        self.pending.push_back(Input { data: data.to_vec(), pts, duration, flags: 0 });
        self.pump(0);
        0
    }

    fn output_full(&self) -> bool {
        self.frames.len() >= MAX_FRAMES || self.pcm.len() >= MAX_PCM
    }

    fn feed(&mut self) {
        let Some(codec) = self.codec.as_ref().map(|c| c.0) else { return };
        while !self.end_sent && (!self.pending.is_empty() || self.draining) {
            // SAFETY: the buffer returned for a dequeued index is valid for `capacity` bytes until queued
            unsafe {
                let index = AMediaCodec_dequeueInputBuffer(codec, 0);
                if index < 0 {
                    return;
                }
                let index = index as usize;
                let Some(input) = self.pending.pop_front() else {
                    AMediaCodec_queueInputBuffer(codec, index, 0, 0, 0, FLAG_END);
                    self.end_sent = true;
                    return;
                };
                let mut capacity = 0;
                let buffer = AMediaCodec_getInputBuffer(codec, index, &mut capacity);
                let size = if buffer.is_null() { 0 } else { input.data.len().min(capacity) };
                if size < input.data.len() {
                    log!("input of {} bytes cut to {size}", input.data.len());
                }
                if size > 0 {
                    core::ptr::copy_nonoverlapping(input.data.as_ptr(), buffer, size);
                }
                let us = input.pts / 10;
                if input.flags == 0 {
                    self.times.push_back((us, input.pts, input.duration));
                    if self.times.len() > 128 {
                        self.times.pop_front();
                    }
                }
                AMediaCodec_queueInputBuffer(codec, index, 0, size, us as u64, input.flags);
            }
        }
    }

    fn read_format(&mut self, codec: *mut AMediaCodec) {
        // SAFETY: the returned format is owned by the caller and deleted below
        unsafe {
            let format = AMediaCodec_getOutputFormat(codec);
            if format.is_null() {
                return;
            }
            let width = get_int(format, "width", 0);
            let height = get_int(format, "height", 0);
            let left = get_int(format, "crop-left", 0);
            let top = get_int(format, "crop-top", 0);
            let right = get_int(format, "crop-right", width - 1);
            let bottom = get_int(format, "crop-bottom", height - 1);
            self.picture = Picture {
                color: get_int(format, "color-format", 21),
                width: (right - left + 1).max(0) as usize,
                height: (bottom - top + 1).max(0) as usize,
                stride: get_int(format, "stride", width).max(width).max(0) as usize,
                slice_height: get_int(format, "slice-height", height).max(height).max(0) as usize,
                left: left.max(0) as usize,
                top: top.max(0) as usize,
                channels: get_int(format, "channel-count", 2).max(1) as usize,
            };
            let rate = get_int(format, "sample-rate", 0);
            AMediaFormat_delete(format);
            let p = &self.picture;
            log!("output {}x{} stride {} color {} channels {} rate {rate}",
                      p.width, p.height, p.stride, p.color, p.channels);
        }
    }

    /// Moves data through the decoder; waits up to `timeout_us` for the first output.
    fn pump(&mut self, mut timeout_us: i64) {
        if self.pending.is_empty() && !self.draining {
            if self.codec.is_none() {
                return;
            }
        } else if !self.open() {
            return;
        }
        self.feed();
        let Some(codec) = self.codec.as_ref().map(|c| c.0) else { return };
        while !self.ended && !self.output_full() {
            let mut info = BufferInfo::default();
            // SAFETY: info is a valid out pointer
            let index = unsafe { AMediaCodec_dequeueOutputBuffer(codec, &mut info, timeout_us) };
            match index {
                FORMAT_CHANGED => self.read_format(codec),
                BUFFERS_CHANGED => {}
                TRY_AGAIN => break,
                i if i < 0 => {
                    log!("decoder error {i}");
                    break;
                }
                i => {
                    // SAFETY: the buffer holds info.size bytes at info.offset until released
                    unsafe {
                        let mut capacity = 0;
                        let buffer = AMediaCodec_getOutputBuffer(codec, i as usize, &mut capacity);
                        let (offset, size) = (info.offset.max(0) as usize, info.size.max(0) as usize);
                        if !buffer.is_null() && size > 0 && offset + size <= capacity {
                            let data = core::slice::from_raw_parts(buffer.add(offset), size);
                            self.take_output(data, info.pts_us);
                        }
                        AMediaCodec_releaseOutputBuffer(codec, i as usize, false);
                    }
                    if info.flags & FLAG_END != 0 {
                        self.ended = true;
                    }
                    timeout_us = 0;
                }
            }
            self.feed();
        }
    }

    fn take_output(&mut self, data: &[u8], us: i64) {
        let found = self.times.iter().position(|t| t.0 == us).and_then(|i| self.times.remove(i));
        let (pts, duration) = found.map_or((us * 10, 0), |t| (t.1, t.2));
        let p = &self.picture;
        match &self.kind {
            Kind::Video { .. } => {
                let mut buffer = core::mem::take(&mut self.spare);
                buffer.clear();
                buffer.extend_from_slice(data);
                self.frames.push_back(Frame {
                    data: buffer,
                    stride: p.stride,
                    slice_height: p.slice_height,
                    left: p.left,
                    top: p.top,
                    width: p.width,
                    height: p.height,
                    planar: p.color == 19,
                    pts,
                    duration,
                });
            }
            Kind::Audio { output, .. } => {
                if self.pcm.is_empty() {
                    self.pcm_pts = pts;
                }
                audio::convert(data, p.channels, output, &mut self.pcm);
            }
        }
    }

    pub fn read(&mut self, out: &mut [u8], sample: &mut Sample) -> Result<i32, ()> {
        sample.size = 0;
        self.pump(0);
        if self.frames.is_empty() && self.pcm.is_empty() && !self.times.is_empty() {
            // the hardware is still working; a drain has no later call to pick the picture up
            self.pump(if self.draining { 200_000 } else { 5_000 });
        }
        let preserve = if self.attrs.preserve_timestamps != 0 { PRESERVE_TIMESTAMPS } else { 0 };
        match &mut self.kind {
            Kind::Video { layout, geometry, .. } => {
                let Some(frame) = self.frames.front() else { return Ok(self.starved()) };
                let actual = Geometry::new(frame.width as u32, frame.height as u32, self.attrs.output_plane_align);
                if actual != *geometry {
                    *geometry = actual;
                    return Ok(STREAM_CHANGE);
                }
                let pitch = if sample.stride != 0 { sample.stride as usize } else { geometry.width as usize };
                let height = geometry.height as usize;
                let size = Frame::output_size(pitch, height);
                if size > out.len() || pitch == 0 {
                    return Err(());
                }
                frame.write(&mut out[..size], pitch, height, *layout);
                sample.size = size as u32;
                sample.pts = frame.pts;
                sample.duration = frame.duration;
                sample.flags |= HAS_PTS | preserve | if frame.duration != 0 { HAS_DURATION } else { 0 };
                if let Some(done) = self.frames.pop_front() {
                    self.spare = done.data;
                }
                if !self.announced {
                    self.announced = true;
                    log!("first picture delivered, {pitch}x{height}");
                }
            }
            Kind::Audio { output, .. } => {
                let block = output.block();
                let size = self.pcm.len().min(out.len()) / block * block;
                if size == 0 {
                    return Ok(self.starved());
                }
                for (to, from) in out.iter_mut().zip(self.pcm.drain(..size)) {
                    *to = from;
                }
                let duration = (size / block) as u64 * 10_000_000 / u64::from(output.rate.max(1));
                sample.size = size as u32;
                sample.pts = self.pcm_pts;
                sample.duration = duration;
                sample.flags |= HAS_PTS | HAS_DURATION | preserve;
                self.pcm_pts += duration as i64;
            }
        }
        Ok(0)
    }

    fn starved(&mut self) -> i32 {
        if self.ended {
            self.restart();
        }
        NEED_MORE_INPUT
    }

    /// Ready for new input after the end of a stream.
    fn restart(&mut self) {
        if let Some(codec) = &self.codec {
            // SAFETY: the codec is started
            unsafe { AMediaCodec_flush(codec.0) };
        }
        self.draining = false;
        self.end_sent = false;
        self.ended = false;
    }

    pub fn drain(&mut self) {
        if self.codec.is_some() || !self.pending.is_empty() {
            self.draining = true;
            self.pump(0);
        }
    }

    pub fn flush(&mut self) {
        self.pending.clear();
        self.frames.clear();
        self.pcm.clear();
        self.times.clear();
        self.restart();
    }
}
