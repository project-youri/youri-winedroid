//! Copying a decoded frame into the layout Media Foundation asked for.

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
    fn luma(&self, x: usize, row: usize) -> usize {
        (self.top + row) * self.stride + self.left + x
    }

    /// The two chroma samples of chroma column `x`, row `row`.
    fn chroma(&self, x: usize, row: usize) -> (u8, u8) {
        let base = self.stride * self.slice_height;
        let at = |i: usize| self.data.get(i).copied().unwrap_or(128);
        if self.planar {
            let stride = self.stride / 2;
            let index = (self.top / 2 + row) * stride + self.left / 2 + x;
            (at(base + index), at(base + stride * (self.slice_height / 2) + index))
        } else {
            let index = base + (self.top / 2 + row) * self.stride + (self.left / 2) * 2 + x * 2;
            (at(index), at(index + 1))
        }
    }

    /// Bytes needed for `height` rows at `pitch`.
    pub fn output_size(pitch: usize, height: usize) -> usize {
        pitch * height + pitch * (height / 2)
    }

    /// Writes the picture to `out`, `pitch` bytes per luma row. `out` is at least `output_size` long.
    pub fn write(&self, out: &mut [u8], pitch: usize, height: usize, layout: Layout) {
        let width = self.width.min(pitch);
        let rows = self.height.min(height);
        out[..pitch * height].fill(16);
        out[pitch * height..].fill(128);
        for row in 0..rows {
            let from = self.luma(0, row);
            if let Some(line) = self.data.get(from..from + width) {
                out[row * pitch..row * pitch + width].copy_from_slice(line);
            }
        }
        let (luma, chroma) = out.split_at_mut(pitch * height);
        let _ = luma;
        for row in 0..rows / 2 {
            for x in 0..width / 2 {
                let (u, v) = self.chroma(x, row);
                match layout {
                    Layout::Nv12 => {
                        chroma[row * pitch + x * 2] = u;
                        chroma[row * pitch + x * 2 + 1] = v;
                    }
                    Layout::I420 | Layout::Yv12 => {
                        let half = pitch / 2;
                        let second = half * (height / 2);
                        let (first, other) = if layout == Layout::I420 { (u, v) } else { (v, u) };
                        chroma[row * half + x] = first;
                        chroma[second + row * half + x] = other;
                    }
                }
            }
        }
    }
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
    fn padded_geometry() {
        let g = Geometry::new(1920, 1080, 15);
        assert_eq!((g.width, g.height, g.visible_height), (1920, 1088, 1080));
    }
}
