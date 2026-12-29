//! The Unix side of wineaaudio.drv: mmdevapi's unix calls on top of AAudio, in shared mode only
//! (Android mixes for us). The structures follow dlls/mmdevapi/unixlib.h.
//!
//! Every function is generic over the pointer size of the caller, so 32-bit programs need no
//! separate set of wrappers: with 64-bit alignment rules the two layouts differ only in pointers.
//! No standard library, which keeps the module a few kilobytes.

#![cfg_attr(not(test), no_std)]

mod stream;
mod sys;
#[cfg(test)]
mod fake;
#[cfg(test)]
mod tests;

use core::cell::UnsafeCell;
use core::ffi::c_void;
use core::ptr::{self, copy_nonoverlapping as copy};
use core::sync::atomic::{AtomicBool, AtomicUsize, Ordering};

use stream::*;

#[cfg(not(test))]
#[panic_handler]
fn panic(_: &core::panic::PanicInfo) -> ! {
    // SAFETY: nothing to unwind
    unsafe { sys::abort() }
}

type Status = i32;
type UnixCall = unsafe extern "C" fn(*mut c_void) -> Status;

/// A pointer or handle as the caller stores it.
trait Ptr: Copy {
    fn addr(self) -> usize;
    fn from_addr(a: usize) -> Self;
    fn get<T>(self) -> *mut T {
        self.addr() as *mut T
    }
}
impl Ptr for u32 {
    fn addr(self) -> usize { self as usize }
    fn from_addr(a: usize) -> Self { a as u32 }
}
impl Ptr for u64 {
    fn addr(self) -> usize { self as usize }
    fn from_addr(a: usize) -> Self { a as u64 }
}

/// Set for 32-bit programs, whose buffers must be in their address space.
static ZERO_BITS: AtomicUsize = AtomicUsize::new(0);

#[repr(C)]
struct Handle {
    lock: UnsafeCell<sys::Mutex>,
    quit: AtomicBool,
    stream: UnsafeCell<Stream>,
}

impl Handle {
    fn lock<R>(&self, f: impl FnOnce(&mut Stream) -> R) -> R {
        // SAFETY: the stream is only reached with the mutex held
        unsafe {
            sys::pthread_mutex_lock(self.lock.get());
            let result = f(&mut *self.stream.get());
            sys::pthread_mutex_unlock(self.lock.get());
            result
        }
    }
}

/// # Safety
/// `h` must come from `create_stream` and not have been released.
unsafe fn handle<'a>(h: u64) -> &'a Handle {
    &*(h as usize as *const Handle)
}

macro_rules! params {
    ($name:ident { $($field:ident: $type:ty),* }) => {
        #[repr(C)]
        struct $name<P> { $($field: $type,)* _p: core::marker::PhantomData<P> }
    };
}

params!(Endpoints { flow: u32, endpoints: P, size: u32, result: i32, num: u32, default_idx: u32 });
params!(Create { name: P, device: P, flow: u32, share: u32, flags: u32, duration: i64, period: i64,
                 format: P, result: i32, channel_count: P, stream: P });
params!(Release { stream: u64, timer_thread: P, result: i32 });
params!(Simple { stream: u64, result: i32 });
params!(RenderBuffer { stream: u64, frames: u32, result: i32, data: P });
params!(RenderDone { stream: u64, frames: u32, flags: u32, result: i32 });
params!(CaptureBuffer { stream: u64, result: i32, data: P, frames: P, flags: P, devpos: P, qpcpos: P });
params!(CaptureDone { stream: u64, done: u32, result: i32 });
params!(Supported { device: P, flow: u32, share: u32, format: P, result: i32 });
params!(MixFormat { device: P, flow: u32, format: P, result: i32 });
params!(Period { device: P, flow: u32, result: i32, default: P, minimum: P });
params!(Query { stream: u64, result: i32, out: P });
params!(Position { stream: u64, device: i32, result: i32, pos: P, qpctime: P });
params!(Volumes { stream: u64, master: f32, volumes: P, session: P });
params!(Event { stream: u64, event: P, result: i32 });
params!(Connect { name: P, priority: u32 });
params!(Property { device: P, flow: u32, guid: P, key: P, result: i32, value: P, buffer: P, buffer_size: P });

/// Declares a unix call taking `&mut $type<P>`.
macro_rules! call {
    ($name:ident, $type:ident, |$p:ident| $body:block) => {
        unsafe extern "C" fn $name<P: Ptr>(args: *mut c_void) -> Status {
            let $p = &mut *args.cast::<$type<P>>();
            $body
            0
        }
    };
}

unsafe extern "C" fn nothing(_: *mut c_void) -> Status {
    0
}

unsafe extern "C" fn process_attach<P: Ptr>(_: *mut c_void) -> Status {
    if core::mem::size_of::<P>() == 4 {
        let mut info = [0usize; 8]; // SYSTEM_BASIC_INFORMATION; [5] is HighestUserAddress
        sys::NtQuerySystemInformation(62, info.as_mut_ptr().cast(), 64, ptr::null_mut());
        ZERO_BITS.store(info[5] | 0x7fff_ffff, Ordering::Relaxed);
    }
    0
}

/// `main_loop_params` is a single handle.
unsafe extern "C" fn main_loop<P: Ptr>(args: *mut c_void) -> Status {
    sys::NtSetEvent((*args.cast::<P>()).addr(), ptr::null_mut());
    0
}

call!(test_connect, Connect, |p| { p.priority = 3 }); // Priority_Preferred

// One "default" endpoint per direction: Android does the routing.
call!(get_endpoint_ids, Endpoints, |p| {
    const SPEAKER: &[u8] = b"Android Speaker\0";
    const MICROPHONE: &[u8] = b"Android Microphone\0";
    let name = if p.flow == 0 { SPEAKER } else { MICROPHONE };
    let needed = 8 + name.len() * 2 + 8;
    (p.num, p.default_idx) = (1, 0);
    if needed > p.size as usize {
        p.size = needed as u32;
        p.result = E_INSUFFICIENT_BUFFER;
    } else {
        let base = p.endpoints.get::<u8>();
        let device = 8 + name.len() * 2;
        base.cast::<[u32; 2]>().write([8, device as u32]);
        for (i, &c) in name.iter().enumerate() {
            base.add(8).cast::<u16>().add(i).write(c as u16);
        }
        copy(b"default\0".as_ptr(), base.add(device), 8);
        p.result = S_OK;
    }
});

call!(create_stream, Create, |p| {
    let stream = p.stream.get::<u64>();
    stream.write(0);
    p.result = if p.share != 0 {
        EXCLUSIVE_MODE_NOT_ALLOWED
    } else if let Some(format) = Format::parse(p.format.get()) {
        match Stream::open(format, p.flow != 0, p.flags, p.duration, p.period, ZERO_BITS.load(Ordering::Relaxed)) {
            Ok(opened) => {
                let memory = sys::calloc(1, core::mem::size_of::<Handle>()).cast::<Handle>();
                if memory.is_null() {
                    E_OUTOFMEMORY
                } else {
                    // zeroed memory is already an unlocked mutex and `quit == false`
                    ptr::write((*memory).stream.get(), opened);
                    p.channel_count.get::<u32>().write(format.channels);
                    stream.write(memory as u64);
                    S_OK
                }
            }
            Err(error) => error,
        }
    } else {
        UNSUPPORTED_FORMAT
    };
});

call!(release_stream, Release, |p| {
    let h = handle(p.stream);
    let timer = p.timer_thread.addr();
    if timer != 0 {
        h.quit.store(true, Ordering::Release);
        sys::NtWaitForSingleObject(timer, 0, ptr::null());
        sys::NtClose(timer);
    }
    let h = p.stream as usize as *mut Handle;
    ptr::drop_in_place((*h).stream.get());
    sys::pthread_mutex_destroy((*h).lock.get());
    sys::free(h.cast());
    p.result = S_OK;
});

/// `timer_loop_params` is the stream handle. Runs until the stream is released.
unsafe extern "C" fn timer_loop(args: *mut c_void) -> Status {
    let h = handle(*args.cast::<u64>());
    let period = h.lock(|s| s.period_rt);
    let (mut time, mut frequency) = (0i64, 0i64);
    sys::NtQueryPerformanceCounter(&mut time, &mut frequency);
    let (mut next, mut delay) = (time + period, -period);
    while !h.quit.load(Ordering::Acquire) {
        h.lock(Stream::tick);
        sys::NtDelayExecution(0, &delay);
        // Wine's counter runs at 10 MHz, the unit of the period: correct the drift by at most half
        sys::NtQueryPerformanceCounter(&mut time, &mut frequency);
        delay = -(period + (next - time).clamp(-period / 2, period / 2));
        next += period;
    }
    0
}

call!(start, Simple, |p| { p.result = handle(p.stream).lock(Stream::start) });
call!(stop, Simple, |p| { p.result = handle(p.stream).lock(Stream::stop) });
call!(reset, Simple, |p| { p.result = handle(p.stream).lock(Stream::reset) });
call!(is_started, Simple, |p| {
    p.result = if handle(p.stream).lock(|s| s.started()) { S_OK } else { S_FALSE };
});

call!(get_render_buffer, RenderBuffer, |p| {
    p.result = match handle(p.stream).lock(|s| s.render_buffer(p.frames)) {
        Ok(data) => {
            if !data.is_null() {
                p.data.get::<P>().write(P::from_addr(data as usize));
            }
            S_OK
        }
        Err(error) => error,
    };
});

call!(release_render_buffer, RenderDone, |p| {
    p.result = handle(p.stream).lock(|s| s.release_render_buffer(p.frames, p.flags));
});

call!(get_capture_buffer, CaptureBuffer, |p| {
    let frames = p.frames.get::<u32>();
    p.result = match handle(p.stream).lock(Stream::capture_buffer) {
        Ok((data, count, position, time)) => {
            p.data.get::<P>().write(P::from_addr(data as usize));
            frames.write(count);
            p.flags.get::<u32>().write(0);
            if let Some(out) = p.devpos.get::<u64>().as_mut() { *out = position; }
            if let Some(out) = p.qpcpos.get::<i64>().as_mut() { *out = time; }
            S_OK
        }
        Err(error) => {
            frames.write(0);
            error
        }
    };
});

call!(release_capture_buffer, CaptureDone, |p| {
    p.result = handle(p.stream).lock(|s| s.release_capture_buffer(p.done));
});

call!(is_format_supported, Supported, |p| {
    p.result = if p.share != 0 {
        EXCLUSIVE_MODE_NOT_ALLOWED
    } else if Format::parse(p.format.get()).is_some() {
        S_OK
    } else {
        UNSUPPORTED_FORMAT
    };
});

// 48 kHz float: stereo out, mono in.
call!(get_mix_format, MixFormat, |p| {
    let channels: u16 = if p.flow == 0 { 2 } else { 1 };
    p.format.get::<WaveFormat>().write_unaligned(WaveFormat {
        tag: TAG_EXTENSIBLE, channels, rate: 48000, bytes_per_sec: 48000 * 4 * channels as u32,
        align: 4 * channels, bits: 32, extra: 22, valid_bits: 32,
        channel_mask: if p.flow == 0 { 3 } else { 4 }, subtype: subtype(TAG_FLOAT),
    });
    p.result = S_OK;
});

call!(get_device_period, Period, |p| {
    if let Some(out) = p.default.get::<i64>().as_mut() { *out = DEFAULT_PERIOD; }
    if let Some(out) = p.minimum.get::<i64>().as_mut() { *out = MIN_PERIOD; }
    p.result = S_OK;
});

/// A value read from a stream into the caller's variable.
unsafe fn query<P: Ptr, T>(args: *mut c_void, read: impl FnOnce(&mut Stream) -> T) -> Status {
    let p = &mut *args.cast::<Query<P>>();
    p.out.get::<T>().write(handle(p.stream).lock(read));
    p.result = S_OK;
    0
}

unsafe extern "C" fn get_buffer_size<P: Ptr>(a: *mut c_void) -> Status {
    query::<P, u32>(a, |s| s.size)
}
unsafe extern "C" fn get_latency<P: Ptr>(a: *mut c_void) -> Status {
    query::<P, i64>(a, |s| s.latency())
}
unsafe extern "C" fn get_current_padding<P: Ptr>(a: *mut c_void) -> Status {
    query::<P, u32>(a, |s| s.padding())
}
unsafe extern "C" fn get_next_packet_size<P: Ptr>(a: *mut c_void) -> Status {
    query::<P, u32>(a, |s| s.packet())
}
unsafe extern "C" fn get_frequency<P: Ptr>(a: *mut c_void) -> Status {
    // shared mode: positions are in bytes
    query::<P, u64>(a, |s| s.format.rate as u64 * s.format.align as u64)
}

call!(get_position, Position, |p| {
    if p.device != 0 {
        p.result = E_NOTIMPL;
    } else {
        let (position, time) = handle(p.stream).lock(Stream::position);
        p.pos.get::<u64>().write(position);
        if let Some(out) = p.qpctime.get::<i64>().as_mut() { *out = time; }
        p.result = S_OK;
    }
});

call!(set_volumes, Volumes, |p| {
    handle(p.stream).lock(|s| s.set_volumes(p.master, p.volumes.get(), p.session.get()));
});

call!(set_event_handle, Event, |p| { p.result = handle(p.stream).lock(|s| s.set_event(p.event.addr())) });

// Only the speaker mask of the render endpoint is answered: stereo.
call!(get_prop_value, Property, |p| {
    // {b3f8fa53-0004-438e-9003-51a46e139bfc}, 2
    const KEY: [u32; 5] = [0xb3f8fa53, 0x438e0004, 0xa4510390, 0xfc9b136e, 2];
    if p.flow == 0 && p.key.get::<[u32; 5]>().read_unaligned() == KEY {
        let value = p.value.get::<u8>(); // PROPVARIANT: vt at 0, the value at 8, in both sizes
        value.cast::<u16>().write(19); // VT_UI4
        value.add(8).cast::<u32>().write(3);
        p.result = S_OK;
    } else {
        p.result = E_NOTIMPL;
    }
});

/// The order of `enum unix_funcs`. Loopback, sample rate, MIDI and aux calls are not implemented.
const fn table<P: Ptr>() -> [UnixCall; 37] {
    let mut t: [UnixCall; 37] = [nothing; 37];
    t[0] = process_attach::<P>;
    t[2] = main_loop::<P>;
    t[3] = get_endpoint_ids::<P>;
    t[4] = create_stream::<P>;
    t[5] = release_stream::<P>;
    t[6] = start::<P>;
    t[7] = stop::<P>;
    t[8] = reset::<P>;
    t[9] = timer_loop;
    t[10] = get_render_buffer::<P>;
    t[11] = release_render_buffer::<P>;
    t[12] = get_capture_buffer::<P>;
    t[13] = release_capture_buffer::<P>;
    t[14] = is_format_supported::<P>;
    t[16] = get_mix_format::<P>;
    t[17] = get_device_period::<P>;
    t[18] = get_buffer_size::<P>;
    t[19] = get_latency::<P>;
    t[20] = get_current_padding::<P>;
    t[21] = get_next_packet_size::<P>;
    t[22] = get_frequency::<P>;
    t[23] = get_position::<P>;
    t[24] = set_volumes::<P>;
    t[25] = set_event_handle::<P>;
    t[27] = test_connect::<P>;
    t[28] = is_started::<P>;
    t[29] = get_prop_value::<P>;
    t
}

#[no_mangle]
pub static __wine_unix_call_funcs: [UnixCall; 37] = table::<u64>();
#[no_mangle]
pub static __wine_unix_call_wow64_funcs: [UnixCall; 37] = table::<u32>();
