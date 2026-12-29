//! WAVEFORMATEX reading and writing, and 16-bit PCM conversion.

use alloc::collections::VecDeque;
use alloc::vec::Vec;

pub const PCM: u16 = 1;
pub const FLOAT: u16 = 3;
pub const RAW_AAC: u16 = 0x00ff;
pub const ADTS_AAC: u16 = 0x1600;
pub const HEAAC: u16 = 0x1610;
const EXTENSIBLE: u16 = 0xfffe;

#[derive(Clone, Debug)]
pub struct Wave {
    pub tag: u16,
    pub channels: u16,
    pub rate: u32,
    pub bits: u16,
    /// Bytes after the 18-byte WAVEFORMATEX.
    pub extra: Vec<u8>,
    /// The whole structure as received.
    pub raw: Vec<u8>,
}

impl Wave {
    pub fn parse(raw: &[u8]) -> Option<Wave> {
        let u16_at = |i: usize| raw.get(i..i + 2).map(|b| u16::from_le_bytes([b[0], b[1]]));
        let mut tag = u16_at(0)?;
        let channels = u16_at(2)?;
        let rate = u32::from_le_bytes(raw.get(4..8)?.try_into().ok()?);
        let bits = u16_at(14)?;
        let size = u16_at(16).unwrap_or(0) as usize;
        let extra = raw.get(18..(18 + size).min(raw.len())).unwrap_or(&[]).to_vec();
        if tag == EXTENSIBLE {
            // the sub format GUID starts 6 bytes into the extension
            tag = u16_at(24)?;
        }
        Some(Wave { tag, channels, rate, bits, extra, raw: raw.to_vec() })
    }

    pub fn is_aac(&self) -> bool {
        matches!(self.tag, RAW_AAC | ADTS_AAC | HEAAC)
    }

    pub fn is_pcm(&self) -> bool {
        (self.tag == PCM && self.bits == 16) || (self.tag == FLOAT && self.bits == 32)
    }

    pub fn block(&self) -> usize {
        usize::from(self.channels.max(1)) * usize::from(self.bits / 8).max(1)
    }

    /// The AudioSpecificConfig the decoder wants, if the type carries one.
    pub fn codec_config(&self) -> &[u8] {
        match self.tag {
            // HEAACWAVEINFO puts 12 bytes of its own before the configuration
            HEAAC => self.extra.get(12..).unwrap_or(&[]),
            RAW_AAC => &self.extra,
            _ => &[],
        }
    }
}

/// Appends interleaved 16-bit samples with `channels` channels to `out` in the format of `wave`.
pub fn convert(input: &[u8], channels: usize, wave: &Wave, out: &mut VecDeque<u8>) {
    let channels = channels.max(1);
    let wanted = usize::from(wave.channels.max(1));
    for frame in input.chunks_exact(channels * 2) {
        for c in 0..wanted {
            let i = c.min(channels - 1) * 2;
            let sample = i16::from_le_bytes([frame[i], frame[i + 1]]);
            if wave.tag == FLOAT {
                out.extend((f32::from(sample) / 32768.0).to_le_bytes());
            } else {
                out.extend(sample.to_le_bytes());
            }
        }
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn heaac_config_follows_its_header() {
        let mut raw = vec![0u8; 18 + 14];
        raw[..2].copy_from_slice(&HEAAC.to_le_bytes());
        raw[2] = 2;
        raw[16] = 14;
        raw[30..32].copy_from_slice(&[0x12, 0x10]);
        let w = Wave::parse(&raw).unwrap();
        assert!(w.is_aac());
        assert_eq!(w.codec_config(), [0x12, 0x10]);
    }

    #[test]
    fn mono_to_stereo_float() {
        let mut raw = vec![0u8; 18];
        raw[0] = 3;
        raw[2] = 2;
        raw[14] = 32;
        let w = Wave::parse(&raw).unwrap();
        let mut out = Default::default();
        convert(&16384i16.to_le_bytes(), 1, &w, &mut out);
        let bytes: Vec<u8> = out.into_iter().collect();
        assert_eq!(bytes, [0.5f32.to_le_bytes(), 0.5f32.to_le_bytes()].concat());
    }
}
