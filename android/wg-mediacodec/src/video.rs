//! Copying a decoded frame into the layout Media Foundation asked for.

use alloc::vec::Vec;

#[derive(Clone, Copy, PartialEq, Eq, Debug)]
pub enum Layout {
    Nv12,
    I420,
    Yv12,
}

/// The size the client sees: `width` x `height` is the padded buffer, `visible_*` the picture inside it.
#[derive(Clone, Copy, PartialEq, Eq, Debug)]
pub struct Geometry {
    pub width: u32,
    pub height: u32,
    pub visible_width: u32,
    pub visible_height: u32,
}

impl Geometry {
    pub fn new(visible_width: u32, visible_height: u32, align: u32) -> Geometry {
        let round = |v: u32| v.saturating_add(align) & !align;
        Geometry { width: round(visible_width), height: round(visible_height), visible_width, visible_height }
    }
}

/// A decoded picture as the codec hands it out.
pub struct Frame {
    pub data: Vec<u8>,
    pub stride: usize,
    pub slice_height: usize,
    pub left: usize,
    pub top: usize,
    pub width: usize,
    pub height: usize,
    /// false: interleaved chroma (NV12); true: two chroma planes (I420)
    pub planar: bool,
    pub pts: i64,
    pub duration: u64,
}

impl Frame {
    /// The picture's data from `at` on; empty when the codec handed out less than it described.
    fn rest(&self, at: usize) -> &[u8] {
        self.data.get(at..).unwrap_or(&[])
    }

    /// Bytes needed for `height` rows at `pitch`.
    pub fn output_size(pitch: usize, height: usize) -> usize {
        pitch * height + pitch * (height / 2)
    }

    /// Writes the picture to `out`, `pitch` bytes per luma row. `out` is `output_size` long.
    /// Whole rows are copied, and only what the picture does not cover is filled.
    pub fn write(&self, out: &mut [u8], pitch: usize, height: usize, layout: Layout) {
        let (width, rows) = (self.width.min(pitch), self.height.min(height));
        let (luma, chroma) = out.split_at_mut(pitch * height);
        for (row, line) in luma.chunks_exact_mut(pitch).enumerate() {
            let start = (self.top + row) * self.stride + self.left;
            let from = if row < rows { self.data.get(start..start + width) } else { None };
            copy_row(line, from.unwrap_or(&[]), 16);
        }

        let (columns, rows) = (width / 2, rows / 2);
        let base = self.stride * self.slice_height;
        // the source rows of chroma row `row`: interleaved pairs, or one plane each
        let pairs = |row: usize| {
            let from = self.rest(base + (self.top / 2 + row) * self.stride + (self.left / 2) * 2);
            &from[..from.len().min(columns * 2)]
        };
        let plane = |row: usize, second: bool| {
            let stride = self.stride / 2;
            let skip = if second { stride * (self.slice_height / 2) } else { 0 };
            let from = self.rest(base + skip + (self.top / 2 + row) * stride + self.left / 2);
            &from[..from.len().min(columns)]
        };

        if layout == Layout::Nv12 {
            for (row, line) in chroma.chunks_exact_mut(pitch).enumerate() {
                if row >= rows {
                    line.fill(128);
                } else if !self.planar {
                    copy_row(line, pairs(row), 128);
                } else {
                    let (u, v) = (plane(row, false), plane(row, true));
                    line.fill(128);
                    for (i, pair) in line[..columns * 2].chunks_exact_mut(2).enumerate() {
                        pair[0] = u.get(i).copied().unwrap_or(128);
                        pair[1] = v.get(i).copied().unwrap_or(128);
                    }
                }
            }
            return;
        }

        let half = pitch / 2;
        chroma.fill(128);
        if half == 0 {
            return;
        }
        let (first, second) = chroma.split_at_mut(half * (height / 2));
        let (u_out, v_out) = if layout == Layout::I420 {
            (first, &mut second[..half * (height / 2)])
        } else {
            (&mut second[..half * (height / 2)], first)
        };
        for (row, (u, v)) in u_out.chunks_exact_mut(half).zip(v_out.chunks_exact_mut(half)).take(rows).enumerate() {
            if self.planar {
                copy_row(u, plane(row, false), 128);
                copy_row(v, plane(row, true), 128);
            } else {
                let from = pairs(row);
                for ((u, v), pair) in u.iter_mut().zip(v.iter_mut()).zip(from.chunks_exact(2)) {
                    (*u, *v) = (pair[0], pair[1]);
                }
                if from.len() % 2 != 0 {
                    u[from.len() / 2] = from[from.len() - 1];
                }
            }
        }
    }
}

/// Copies what fits of `from` to the start of `to` and fills the rest with `pad`.
fn copy_row(to: &mut [u8], from: &[u8], pad: u8) {
    let n = to.len().min(from.len());
    to[..n].copy_from_slice(&from[..n]);
    to[n..].fill(pad);
}

#[cfg(test)]
mod tests {
    use super::*;

    fn frame(planar: bool) -> Frame {
        // 4x2 picture in a 4x4 coded buffer
        let mut data = vec![0u8; 16 + 8];
        data[..8].copy_from_slice(&[1, 2, 3, 4, 5, 6, 7, 8]);
        if planar {
            data[16..18].copy_from_slice(&[10, 11]);
            data[20..22].copy_from_slice(&[20, 21]);
        } else {
            data[16..20].copy_from_slice(&[10, 20, 11, 21]);
        }
        Frame { data, stride: 4, slice_height: 4, left: 0, top: 0, width: 4, height: 2, planar, pts: 0, duration: 0 }
    }

    #[test]
    fn layouts() {
        for planar in [false, true] {
            let mut out = vec![0; Frame::output_size(4, 2)];
            frame(planar).write(&mut out, 4, 2, Layout::Nv12);
            assert_eq!(out, [1, 2, 3, 4, 5, 6, 7, 8, 10, 20, 11, 21]);
            frame(planar).write(&mut out, 4, 2, Layout::I420);
            assert_eq!(&out[8..], [10, 11, 20, 21]);
            frame(planar).write(&mut out, 4, 2, Layout::Yv12);
            assert_eq!(&out[8..], [20, 21, 10, 11]);
        }
    }

    #[test]
    fn padding_around_the_picture_and_data_cut_short() {
        // the output is wider and taller than the picture, and the last chroma row is missing
        let mut f = frame(false);
        f.data.truncate(16);
        let mut out = vec![7; Frame::output_size(6, 4)];
        f.write(&mut out, 6, 4, Layout::Nv12);
        assert_eq!(out[..12], [1, 2, 3, 4, 16, 16, 5, 6, 7, 8, 16, 16]);
        assert!(out[12..24].iter().all(|&v| v == 16));
        assert!(out[24..].iter().all(|&v| v == 128));
    }

    #[test]
    fn padded_geometry() {
        let g = Geometry::new(1920, 1080, 15);
        assert_eq!((g.width, g.height, g.visible_height), (1920, 1088, 1080));
    }
}
