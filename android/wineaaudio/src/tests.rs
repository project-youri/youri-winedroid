use std::ffi::c_void;
use std::mem::size_of;

use super::*;
use crate::fake::{Device, DEVICE};

fn pcm16(channels: u16) -> WaveFormat {
    WaveFormat { tag: TAG_PCM, channels, rate: 8000, bytes_per_sec: 16000 * channels as u32,
                 align: 2 * channels, bits: 16, extra: 0, valid_bits: 0, channel_mask: 0, subtype: [0; 16] }
}

/// Mono, 160 frames of buffer, 80 per period.
fn open(capture: bool) -> Stream {
    DEVICE.set(Device { align: 2, ..Device::default() });
    let format = unsafe { Format::parse(&pcm16(1)) }.unwrap();
    Stream::open(format, capture, 0, 200_000, 0, 0).ok().unwrap()
}

fn room(frames: i32) {
    DEVICE.with_borrow_mut(|d| d.room = frames);
}

fn render(s: &mut Stream, samples: &[i16]) {
    let data = s.render_buffer(samples.len() as u32).unwrap().cast::<i16>();
    unsafe { data.copy_from_nonoverlapping(samples.as_ptr(), samples.len()) };
    assert_eq!(s.release_render_buffer(samples.len() as u32, 0), S_OK);
}

fn played() -> Vec<i16> {
    DEVICE.with_borrow(|d| d.written.chunks(2).map(|c| i16::from_le_bytes([c[0], c[1]])).collect())
}

#[test]
fn layouts_match_the_c_structures() {
    assert_eq!(size_of::<WaveFormat>(), 40);
    assert_eq!((size_of::<Create<u32>>(), size_of::<Create<u64>>()), (56, 80));
    assert_eq!((size_of::<Position<u32>>(), size_of::<Position<u64>>()), (24, 32));
    assert_eq!((size_of::<CaptureBuffer<u32>>(), size_of::<CaptureBuffer<u64>>()), (32, 56));
    assert_eq!((size_of::<Property<u32>>(), size_of::<Property<u64>>()), (32, 64));
}

#[test]
fn render_keeps_order_across_the_wrap() {
    let mut s = open(false);
    let all: Vec<i16> = (1..=300).collect();
    for part in all.chunks(100) {
        room(100);
        render(&mut s, part);
        assert_eq!(s.start(), S_OK);
        s.tick();
        assert_eq!(s.stop(), S_OK);
        DEVICE.with_borrow_mut(|d| d.played = (d.written.len() / 2) as i64);
    }
    assert_eq!(played(), all);
}

#[test]
fn padding_and_position_follow_the_device() {
    let mut s = open(false);
    render(&mut s, &[5; 100]);
    room(60);
    assert_eq!(s.start(), S_OK);
    assert_eq!((s.padding(), s.position().0), (100, 0));
    DEVICE.with_borrow_mut(|d| d.played = 50);
    assert_eq!((s.padding(), s.position().0), (50, 100));
    assert!(s.render_buffer(111).is_err());
    assert_eq!(s.stop(), S_OK);
    assert_eq!(s.reset(), S_OK);
    assert_eq!((s.padding(), s.position().0), (0, 0));
}

#[test]
fn volume_applies_to_what_is_sent() {
    let mut s = open(false);
    unsafe { s.set_volumes(0.5, [1.0].as_ptr(), [1.0].as_ptr()) };
    render(&mut s, &[1000, -1000]);
    room(10);
    assert_eq!(s.start(), S_OK);
    assert_eq!(played(), [500, -500]);
}

#[test]
fn capture_delivers_whole_periods() {
    let mut s = open(true);
    DEVICE.with_borrow_mut(|d| d.capture = (0..400u32).flat_map(|i| (i as i16).to_le_bytes()).collect());
    assert!(s.capture_buffer().is_err());
    assert_eq!(s.start(), S_OK);
    let mut next = 0;
    for _ in 0..5 {
        s.tick();
        let (data, frames, position, _) = s.capture_buffer().unwrap();
        assert_eq!((frames, position), (80, next as u64));
        let got = unsafe { std::slice::from_raw_parts(data.cast::<i16>(), 80) };
        assert!(got.iter().copied().eq(next..next + 80));
        assert_eq!(s.release_capture_buffer(80), S_OK);
        next += 80;
    }
}

/// The table 32-bit programs go through.
#[test]
fn the_wow64_table_reads_32_bit_blocks() {
    let format = pcm16(9);
    assert!(unsafe { Format::parse(&format) }.is_none());
    let mut supported = Supported::<u32> { device: 0, flow: 0, share: 1, format: 0, result: 0,
                                           _p: Default::default() };
    unsafe { __wine_unix_call_wow64_funcs[14]((&mut supported as *mut Supported<u32>).cast::<c_void>()) };
    assert_eq!(supported.result, EXCLUSIVE_MODE_NOT_ALLOWED);
}

#[test]
fn a_stream_through_the_native_table() {
    DEVICE.set(Device { align: 2, ..Device::default() });
    fn call<T>(index: usize, params: &mut T) {
        unsafe { __wine_unix_call_funcs[index]((params as *mut T).cast()) };
    }
    let format = pcm16(1);
    let (mut handle, mut channels, mut frames) = (0u64, 0u32, 0u32);
    let mut create = Create::<u64> { name: 0, device: 0, flow: 0, share: 0, flags: 0, duration: 200_000,
        period: 0, format: &format as *const _ as u64, result: -1,
        channel_count: &mut channels as *mut _ as u64, stream: &mut handle as *mut _ as u64,
        _p: Default::default() };
    call(4, &mut create);
    assert_eq!((create.result, channels), (S_OK, 1));
    let mut size = Query::<u64> { stream: handle, result: -1, out: &mut frames as *mut _ as u64,
                                  _p: Default::default() };
    call(18, &mut size);
    assert_eq!((size.result, frames), (S_OK, 160));
    let mut release = Release::<u64> { stream: handle, timer_thread: 0, result: -1, _p: Default::default() };
    call(5, &mut release);
    assert_eq!(release.result, S_OK);
    assert_eq!(DEVICE.with_borrow(|d| (d.closed, d.freed)), (1, 2));
}
