//! One AAudio stream behind a WASAPI shared mode stream.
//!
//! The application fills a ring buffer through GetBuffer/ReleaseBuffer. The timer thread (a Wine
//! thread blocked in the unix call, so it may signal Wine events) moves data between the ring and
//! AAudio every period without blocking. AAudio's callback threads are not used: they are not Wine
//! threads and could not call NtSetEvent.

use core::ptr::{copy_nonoverlapping as copy, null_mut, write_bytes};

use crate::sys::*;

pub const S_OK: i32 = 0;
pub const S_FALSE: i32 = 1;
pub const E_NOTIMPL: i32 = 0x8000_4001u32 as i32;
pub const E_FAIL: i32 = 0x8000_4005u32 as i32;
pub const E_OUTOFMEMORY: i32 = 0x8007_000Eu32 as i32;
pub const E_INSUFFICIENT_BUFFER: i32 = 0x8007_007Au32 as i32;
const E_INVALID_NAME: i32 = 0x8007_007Bu32 as i32;
const fn audclnt(code: u32) -> i32 {
    (0x8889_0000 | code) as i32
}
const DEVICE_INVALIDATED: i32 = audclnt(0x04);
const NOT_STOPPED: i32 = audclnt(0x05);
const BUFFER_TOO_LARGE: i32 = audclnt(0x06);
const OUT_OF_ORDER: i32 = audclnt(0x07);
pub const UNSUPPORTED_FORMAT: i32 = audclnt(0x08);
const INVALID_SIZE: i32 = audclnt(0x09);
const BUFFER_OPERATION_PENDING: i32 = audclnt(0x0b);
pub const EXCLUSIVE_MODE_NOT_ALLOWED: i32 = audclnt(0x0e);
const ENDPOINT_CREATE_FAILED: i32 = audclnt(0x0f);
const SERVICE_NOT_RUNNING: i32 = audclnt(0x10);
const EVENTHANDLE_NOT_EXPECTED: i32 = audclnt(0x11);
const EVENTHANDLE_NOT_SET: i32 = audclnt(0x14);
const BUFFER_EMPTY: i32 = 0x0889_0001;

const EVENT_CALLBACK: u32 = 0x0004_0000;
const SILENT: u32 = 2;
pub const DEFAULT_PERIOD: i64 = 100_000; // 10 ms
pub const MIN_PERIOD: i64 = 50_000; // 5 ms
pub const MAX_CHANNELS: usize = 8;

#[derive(Clone, Copy, PartialEq, Debug)]
pub enum Sample {
    I16,
    I24,
    I32,
    F32,
}

#[derive(Clone, Copy)]
pub struct Format {
    pub sample: Sample,
    pub rate: u32,
    pub channels: u32,
    pub align: u32,
}

/// `WAVEFORMATEXTENSIBLE`; the first five fields and `extra` are `WAVEFORMATEX`.
#[repr(C, packed)]
pub struct WaveFormat {
    pub tag: u16,
    pub channels: u16,
    pub rate: u32,
    pub bytes_per_sec: u32,
    pub align: u16,
    pub bits: u16,
    pub extra: u16,
    pub valid_bits: u16,
    pub channel_mask: u32,
    pub subtype: [u8; 16],
}

pub const TAG_PCM: u16 = 1;
pub const TAG_FLOAT: u16 = 3;
pub const TAG_EXTENSIBLE: u16 = 0xfffe;

/// KSDATAFORMAT_SUBTYPE_* GUID for a wave format tag, as bytes.
pub const fn subtype(tag: u16) -> [u8; 16] {
    [tag as u8, (tag >> 8) as u8, 0, 0, 0, 0, 0x10, 0, 0x80, 0, 0, 0xaa, 0, 0x38, 0x9b, 0x71]
}

impl Format {
    /// None if AAudio cannot take this format.
    ///
    /// # Safety
    /// `wave` is null or points to a WAVEFORMATEX, or a WAVEFORMATEXTENSIBLE if its tag says so.
    pub unsafe fn parse(wave: *const WaveFormat) -> Option<Self> {
        if wave.is_null() {
            return None;
        }
        let (mut tag, channels, rate, align, bits) =
            ((*wave).tag, (*wave).channels as u32, (*wave).rate, (*wave).align as u32, (*wave).bits);
        if tag == TAG_EXTENSIBLE {
            let guid = (*wave).subtype;
            tag = if guid == subtype(TAG_PCM) { TAG_PCM } else if guid == subtype(TAG_FLOAT) { TAG_FLOAT } else { 0 };
        }
        let sample = match (tag, bits) {
            (TAG_FLOAT, 32) => Sample::F32,
            (TAG_PCM, 16) => Sample::I16,
            (TAG_PCM, 24) => Sample::I24,
            (TAG_PCM, 32) => Sample::I32,
            _ => return None,
        };
        if channels == 0 || channels as usize > MAX_CHANNELS || !(8000..=192_000).contains(&rate) {
            return None;
        }
        Some(Self { sample, rate, channels, align })
    }

    fn frames(&self, duration: i64) -> u32 {
        ((self.rate as i64 * duration + 5_000_000) / 10_000_000) as u32
    }
}

/// Memory the application can reach, so it must come from Wine (below 4 GB for 32-bit programs).
fn alloc_vm(mut size: usize, zero_bits: usize) -> *mut u8 {
    let mut base = null_mut();
    // SAFETY: valid out pointers; -1 is the current process; MEM_COMMIT, PAGE_READWRITE
    let status = unsafe { NtAllocateVirtualMemory(-1, &mut base, zero_bits, &mut size, 0x1000, 4) };
    if status == 0 { base } else { null_mut() }
}

fn free_vm(base: &mut *mut u8) {
    let mut size = 0;
    if !base.is_null() {
        // SAFETY: allocated by alloc_vm; MEM_RELEASE
        unsafe { NtFreeVirtualMemory(-1, base, &mut size, 0x8000) };
        *base = null_mut();
    }
}

/// 100 ns ticks since boot, from the same counter Windows programs read.
fn now() -> i64 {
    let (mut count, mut frequency) = (0i64, 0i64);
    // SAFETY: valid out pointers
    unsafe { NtQueryPerformanceCounter(&mut count, &mut frequency) };
    (count as i128 * 10_000_000 / frequency as i128) as i64
}

pub fn log(what: &str, code: i32) {
    // SAFETY: AAudio returns a static string
    #[cfg(not(test))]
    let text = unsafe { core::ffi::CStr::from_ptr(AAudio_convertResultToText(code)) }.to_bytes();
    #[cfg(test)]
    let text: &[u8] = b"error";
    let _ = code;
    for part in [b"wineaaudio: ".as_slice(), what.as_bytes(), b": ", text, b"\n"] {
        // SAFETY: a valid slice to stderr
        unsafe { write(2, part.as_ptr(), part.len()) };
    }
}

pub struct Stream {
    aa: *mut AAudioStream,
    pub format: Format,
    capture: bool,
    flags: u32,
    event: usize,
    started: bool,
    pub period_rt: i64,
    period: u32,
    pub size: u32,
    aa_size: u32,
    /// render: frames in the ring not yet pushed; capture: frames ready to read
    queued: u32,
    rd: u32,
    wr: u32,
    /// render: frames given by the application; capture: frames it consumed
    written: u64,
    last_pos: u64,
    /// render: frames handed to AAudio since the last reset
    pushed: u64,
    /// AAudio's framesRead at reset time
    base_read: i64,
    ring: *mut u8,
    tmp: *mut u8,
    tmp_frames: u32,
    scratch: *mut u8,
    /// frames of the buffer the application holds; negative when it is `tmp`
    held_buffer: i32,
    volumes: [f32; MAX_CHANNELS],
    zero_bits: usize,
}

impl Stream {
    pub fn open(format: Format, capture: bool, flags: u32, duration: i64, period: i64,
                zero_bits: usize) -> Result<Self, i32> {
        let period_rt = if period != 0 { period.max(MIN_PERIOD) } else { DEFAULT_PERIOD };
        let mut s = Self {
            aa: null_mut(), format, capture, flags, event: 0, started: false, period_rt,
            period: format.frames(period_rt), size: format.frames(duration.max(period_rt * 2)), aa_size: 0,
            queued: 0, rd: 0, wr: 0, written: 0, last_pos: 0, pushed: 0, base_read: 0,
            ring: null_mut(), tmp: null_mut(), tmp_frames: 0, scratch: null_mut(), held_buffer: 0,
            volumes: [1.0; MAX_CHANNELS], zero_bits,
        };
        let aa_format = match format.sample {
            Sample::I16 => 1,
            Sample::F32 => 2,
            Sample::I24 => 3,
            Sample::I32 => 4,
        };
        // SAFETY: the builder and stream pointers come from AAudio and are used as it documents
        unsafe {
            let mut builder = null_mut();
            let mut result = AAudio_createStreamBuilder(&mut builder);
            if result == OK {
                AAudioStreamBuilder_setDirection(builder, capture as i32);
                AAudioStreamBuilder_setPerformanceMode(builder, 12); // low latency
                AAudioStreamBuilder_setSharingMode(builder, 1); // shared
                AAudioStreamBuilder_setSampleRate(builder, format.rate as i32);
                AAudioStreamBuilder_setChannelCount(builder, format.channels as i32);
                AAudioStreamBuilder_setFormat(builder, aa_format);
                if !capture {
                    AAudioStreamBuilder_setUsage(builder, 14); // game
                }
                result = AAudioStreamBuilder_openStream(builder, &mut s.aa);
                AAudioStreamBuilder_delete(builder);
            }
            if result != OK {
                log("cannot open a stream", result);
                s.aa = null_mut();
                return Err(if result == NO_SERVICE { SERVICE_NOT_RUNNING } else { ENDPOINT_CREATE_FAILED });
            }
            if !capture {
                // two bursts: the smallest buffer that does not underrun on a busy CPU
                AAudioStream_setBufferSizeInFrames(s.aa, AAudioStream_getFramesPerBurst(s.aa) * 2);
            }
            s.aa_size = AAudioStream_getBufferSizeInFrames(s.aa) as u32;
        }
        let bytes = s.bytes(s.size);
        s.ring = alloc_vm(bytes, zero_bits); // fresh pages are zero, which is silence
        s.scratch = alloc_vm(bytes, zero_bits);
        if s.ring.is_null() || s.scratch.is_null() {
            return Err(E_OUTOFMEMORY); // Drop closes the stream
        }
        Ok(s)
    }

    fn bytes(&self, frames: u32) -> usize {
        frames as usize * self.format.align as usize
    }

    /// # Safety
    /// `frame` must be below `self.size`.
    unsafe fn at(&self, frame: u32) -> *mut u8 {
        self.ring.add(self.bytes(frame))
    }

    /// Frames given to AAudio but not yet played.
    fn in_flight(&self) -> u64 {
        // SAFETY: an open stream
        let played = unsafe { AAudioStream_getFramesRead(self.aa) } - self.base_read;
        self.pushed - (played.max(0) as u64).min(self.pushed)
    }

    /// The padding WASAPI reports.
    pub fn padding(&self) -> u32 {
        if self.capture { self.queued } else { self.queued + self.in_flight() as u32 }
    }

    fn scale(&self, data: *mut u8, frames: u32) {
        let samples = frames as usize * self.format.channels as usize;
        let volume = |i: usize| self.volumes[i % self.format.channels as usize];
        // SAFETY: `data` holds `frames` frames of this format; unaligned access is used throughout
        unsafe {
            for i in 0..samples {
                match self.format.sample {
                    Sample::F32 => {
                        let p = data.cast::<f32>().add(i);
                        p.write_unaligned(p.read_unaligned() * volume(i));
                    }
                    Sample::I16 => {
                        let p = data.cast::<i16>().add(i);
                        p.write_unaligned((p.read_unaligned() as f32 * volume(i)) as i16);
                    }
                    Sample::I32 => {
                        let p = data.cast::<i32>().add(i);
                        p.write_unaligned((p.read_unaligned() as f64 * volume(i) as f64) as i32);
                    }
                    Sample::I24 => {
                        let p = data.add(i * 3);
                        let v = i32::from_le_bytes([0, *p, *p.add(1), *p.add(2)]) >> 8;
                        let v = ((v as f64 * volume(i) as f64) as i32).to_le_bytes();
                        copy(v.as_ptr(), p, 3);
                    }
                }
            }
        }
    }

    /// Push queued ring data to AAudio without blocking.
    fn render_push(&mut self) {
        let unity = self.volumes.iter().all(|&v| v == 1.0);
        while self.queued != 0 {
            let n = self.queued.min(self.size - self.rd);
            // SAFETY: rd + n stays inside the ring, and scratch is as large as the ring
            let sent = unsafe {
                let mut data = self.at(self.rd);
                if !unity {
                    copy(data, self.scratch, self.bytes(n));
                    self.scale(self.scratch, n);
                    data = self.scratch;
                }
                AAudioStream_write(self.aa, data.cast(), n as i32, 0)
            };
            if sent <= 0 {
                break; // full or failed: retry next period
            }
            self.rd = (self.rd + sent as u32) % self.size;
            self.queued -= sent as u32;
            self.pushed += sent as u64;
            if (sent as u32) < n {
                break;
            }
        }
    }

    fn capture_pull(&mut self) {
        loop {
            let n = (self.size - self.queued).min(self.size - self.wr);
            if n == 0 {
                break;
            }
            // SAFETY: wr + n stays inside the ring
            let got = unsafe { AAudioStream_read(self.aa, self.at(self.wr).cast(), n as i32, 0) };
            if got <= 0 {
                break;
            }
            self.wr = (self.wr + got as u32) % self.size;
            self.queued += got as u32;
            if (got as u32) < n {
                break;
            }
        }
    }

    /// One period of the timer thread.
    pub fn tick(&mut self) {
        if !self.started {
            return;
        }
        if self.capture { self.capture_pull() } else { self.render_push() }
        if self.event != 0 {
            // SAFETY: the application's event handle
            unsafe { NtSetEvent(self.event, null_mut()) };
        }
    }

    pub fn start(&mut self) -> i32 {
        if self.flags & EVENT_CALLBACK != 0 && self.event == 0 {
            return EVENTHANDLE_NOT_SET;
        }
        if self.started {
            return NOT_STOPPED;
        }
        if !self.capture {
            self.render_push();
        }
        // SAFETY: an open stream
        let result = unsafe { AAudioStream_requestStart(self.aa) };
        if result != OK {
            log("cannot start", result);
            return if result == DISCONNECTED { DEVICE_INVALIDATED } else { E_FAIL };
        }
        self.started = true;
        S_OK
    }

    pub fn stop(&mut self) -> i32 {
        if !self.started {
            return S_FALSE;
        }
        // Render is paused, not stopped, so data in flight resumes on the next Start.
        // SAFETY: an open stream
        unsafe {
            if self.capture { AAudioStream_requestStop(self.aa) } else { AAudioStream_requestPause(self.aa) };
        }
        self.started = false;
        S_OK
    }

    pub fn reset(&mut self) -> i32 {
        if self.started {
            return NOT_STOPPED;
        }
        if self.held_buffer != 0 {
            return BUFFER_OPERATION_PENDING;
        }
        if self.capture {
            self.written += self.queued as u64;
        } else {
            // Flush is best effort; whatever AAudio keeps is left out by moving the base.
            // SAFETY: an open stream
            unsafe {
                AAudioStream_requestFlush(self.aa);
                self.base_read = AAudioStream_getFramesWritten(self.aa);
            }
            (self.pushed, self.written, self.last_pos) = (0, 0, 0);
        }
        (self.queued, self.rd, self.wr) = (0, 0, 0);
        S_OK
    }

    fn tmp(&mut self, frames: u32) -> *mut u8 {
        if self.tmp_frames < frames {
            free_vm(&mut self.tmp);
            self.tmp = alloc_vm(self.bytes(frames), self.zero_bits);
            self.tmp_frames = if self.tmp.is_null() { 0 } else { frames };
        }
        self.tmp
    }

    pub fn render_buffer(&mut self, frames: u32) -> Result<*mut u8, i32> {
        if self.held_buffer != 0 {
            return Err(OUT_OF_ORDER);
        }
        if frames == 0 {
            return Ok(null_mut());
        }
        if self.padding().saturating_add(frames) > self.size {
            return Err(BUFFER_TOO_LARGE);
        }
        let wraps = self.wr + frames > self.size;
        // SAFETY: wr is inside the ring
        let data = if wraps { self.tmp(frames) } else { unsafe { self.at(self.wr) } };
        if data.is_null() {
            return Err(E_OUTOFMEMORY);
        }
        self.held_buffer = if wraps { -(frames as i32) } else { frames as i32 };
        // SAFETY: `data` holds `frames` frames
        unsafe { write_bytes(data, 0, self.bytes(frames)) };
        Ok(data)
    }

    pub fn release_render_buffer(&mut self, frames: u32, flags: u32) -> i32 {
        if frames == 0 {
            self.held_buffer = 0;
            return S_OK;
        }
        if self.held_buffer == 0 {
            return OUT_OF_ORDER;
        }
        if frames > self.held_buffer.unsigned_abs() {
            return INVALID_SIZE;
        }
        // SAFETY: the held buffer holds at least `frames` frames, and both copies stay in the ring
        unsafe {
            let data = if self.held_buffer < 0 { self.tmp } else { self.at(self.wr) };
            if flags & SILENT != 0 {
                write_bytes(data, 0, self.bytes(frames));
            }
            if self.held_buffer < 0 {
                let first = frames.min(self.size - self.wr);
                copy(data, self.at(self.wr), self.bytes(first));
                copy(data.add(self.bytes(first)), self.ring, self.bytes(frames - first));
            }
        }
        self.wr = (self.wr + frames) % self.size;
        self.queued += frames;
        self.written += frames as u64;
        self.held_buffer = 0;
        S_OK
    }

    /// The next packet's size in frames, 0 when a full period has not arrived.
    pub fn packet(&self) -> u32 {
        if self.queued < self.period { 0 } else { self.period }
    }

    /// Data, frames, device position and time of the next capture packet.
    pub fn capture_buffer(&mut self) -> Result<(*mut u8, u32, u64, i64), i32> {
        if self.held_buffer != 0 {
            return Err(OUT_OF_ORDER);
        }
        let frames = self.packet();
        if frames == 0 {
            return Err(BUFFER_EMPTY);
        }
        // SAFETY: rd is inside the ring
        let mut data = unsafe { self.at(self.rd) };
        if self.rd + frames > self.size {
            data = self.tmp(frames);
            if data.is_null() {
                return Err(E_OUTOFMEMORY);
            }
            let first = self.size - self.rd;
            // SAFETY: both parts are inside the ring and `data` holds `frames` frames
            unsafe {
                copy(self.at(self.rd), data, self.bytes(first));
                copy(self.ring, data.add(self.bytes(first)), self.bytes(frames - first));
            }
        }
        self.held_buffer = frames as i32;
        Ok((data, frames, self.written, now()))
    }

    pub fn release_capture_buffer(&mut self, done: u32) -> i32 {
        if done != 0 {
            if self.held_buffer == 0 {
                return OUT_OF_ORDER;
            }
            if self.held_buffer as u32 != done {
                return INVALID_SIZE;
            }
            self.written += done as u64;
            self.queued -= done;
            self.rd = (self.rd + done) % self.size;
        }
        self.held_buffer = 0;
        S_OK
    }

    /// Bytes played (or captured), never going backwards, and the time of the reading.
    pub fn position(&mut self) -> (u64, i64) {
        let frames = if self.capture {
            self.written + self.queued as u64
        } else {
            self.written.saturating_sub(self.padding() as u64) // AAudio's own clock
        };
        self.last_pos = self.last_pos.max(frames);
        (self.last_pos * self.format.align as u64, now())
    }

    pub fn latency(&self) -> i64 {
        self.aa_size as i64 * 10_000_000 / self.format.rate as i64 + self.period_rt
    }

    /// # Safety
    /// Both arrays hold one value per channel.
    pub unsafe fn set_volumes(&mut self, master: f32, volumes: *const f32, session: *const f32) {
        for i in 0..self.format.channels as usize {
            self.volumes[i] = *volumes.add(i) * *session.add(i) * master;
        }
    }

    pub fn set_event(&mut self, event: usize) -> i32 {
        if self.flags & EVENT_CALLBACK == 0 {
            return EVENTHANDLE_NOT_EXPECTED;
        }
        if self.event != 0 {
            return E_INVALID_NAME;
        }
        self.event = event;
        S_OK
    }

    pub fn started(&self) -> bool {
        self.started
    }
}

impl Drop for Stream {
    fn drop(&mut self) {
        if !self.aa.is_null() {
            // SAFETY: an open stream, closed once
            unsafe {
                AAudioStream_requestStop(self.aa);
                AAudioStream_close(self.aa);
            }
        }
        free_vm(&mut self.ring);
        free_vm(&mut self.tmp);
        free_vm(&mut self.scratch);
    }
}
