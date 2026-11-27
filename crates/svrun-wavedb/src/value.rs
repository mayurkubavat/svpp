//! Planar 4-state bit-vector representation matching `svrun::value::StateBuffer`.
//!
//! Each bit uses the two-plane `(val, xz)` encoding:
//! - `0` -> `(val = 0, xz = 0)`
//! - `1` -> `(val = 1, xz = 0)`
//! - `X` -> `(val = 0, xz = 1)`
//! - `Z` -> `(val = 1, xz = 1)`

use std::fmt;

/// Single IEEE 1800 4-state logic value.
#[derive(Clone, Copy, Debug, PartialEq, Eq, Hash)]
pub enum WaveBit4 {
    /// Known logic zero `(val=0, xz=0)`.
    Zero,
    /// Known logic one `(val=1, xz=0)`.
    One,
    /// Unknown logic value `(val=0, xz=1)`.
    X,
    /// High-impedance logic value `(val=1, xz=1)`.
    Z,
}

impl WaveBit4 {
    /// Returns the planar `(val, xz)` bit pair for this 4-state value.
    #[must_use]
    pub const fn to_planes(self) -> (bool, bool) {
        match self {
            Self::Zero => (false, false),
            Self::One => (true, false),
            Self::X => (false, true),
            Self::Z => (true, true),
        }
    }

    /// Reconstructs a [`WaveBit4`] from planar `(val, xz)` bits.
    #[must_use]
    pub const fn from_planes(val: bool, xz: bool) -> Self {
        match (val, xz) {
            (false, false) => Self::Zero,
            (true, false) => Self::One,
            (false, true) => Self::X,
            (true, true) => Self::Z,
        }
    }

    /// Converts to lowercase VCD/SystemVerilog bit character (`0`, `1`, `x`, `z`).
    #[must_use]
    pub const fn to_char(self) -> char {
        match self {
            Self::Zero => '0',
            Self::One => '1',
            Self::X => 'x',
            Self::Z => 'z',
        }
    }

    /// Parses a VCD, FST, or IEEE 1164 character into a 4-state bit.
    #[must_use]
    pub const fn from_char(ch: char) -> Option<Self> {
        match ch {
            '0' | 'l' | 'L' => Some(Self::Zero),
            '1' | 'h' | 'H' => Some(Self::One),
            'x' | 'X' | 'u' | 'U' | 'w' | 'W' | '-' | '?' => Some(Self::X),
            'z' | 'Z' => Some(Self::Z),
            _ => None,
        }
    }
}

impl fmt::Display for WaveBit4 {
    fn fmt(&self, f: &mut fmt::Formatter<'_>) -> fmt::Result {
        f.write_str(match self {
            Self::Zero => "0",
            Self::One => "1",
            Self::X => "x",
            Self::Z => "z",
        })
    }
}

/// Number of `u32` words needed to store `width` bits in planar `(val, xz)` format.
#[must_use]
#[inline]
pub const fn word_count(width: u32) -> usize {
    let w = if width == 0 { 1 } else { width };
    w.div_ceil(32) as usize
}

/// Bitmask clearing unused MSB positions in the highest `u32` word for `width`.
#[must_use]
#[inline]
pub const fn top_word_mask(width: u32) -> u32 {
    if width == 0 {
        return 1;
    }
    let rem = width % 32;
    if rem == 0 {
        u32::MAX
    } else {
        (1u32 << rem) - 1
    }
}

/// Planar 4-state logic vector matching `svrun::value::StateBuffer` and `Logic4`.
#[derive(Clone, Debug, PartialEq, Eq, Hash)]
pub struct WaveValue {
    /// Vector width in bits (minimum `1`).
    pub width: u32,
    /// Planar value words (`bit = 1` for `One` and `Z`).
    pub val_words: Vec<u32>,
    /// Planar unknown/high-Z words (`bit = 1` for `X` and `Z`).
    pub xz_words: Vec<u32>,
    /// True if this sample came from a procedural `force` override.
    pub forced: bool,
    /// True if the underlying SystemVerilog signal is signed.
    pub signed: bool,
}

impl WaveValue {
    /// Constructs a `WaveValue` from raw `(val, xz)` planes, resizing to `word_count(width)`
    /// and masking unused MSB bits above `width`.
    #[must_use]
    pub fn from_planes(
        width: u32,
        signed: bool,
        mut val_words: Vec<u32>,
        mut xz_words: Vec<u32>,
        forced: bool,
    ) -> Self {
        let w = width.max(1);
        let words = word_count(w);
        val_words.resize(words, 0);
        xz_words.resize(words, 0);
        let mut out = Self {
            width: w,
            val_words,
            xz_words,
            forced,
            signed,
        };
        out.mask_top();
        out
    }

    /// Constructs an all-zero known value of `width` bits.
    #[must_use]
    pub fn zero(width: u32, signed: bool) -> Self {
        let w = width.max(1);
        let words = word_count(w);
        Self {
            width: w,
            val_words: vec![0; words],
            xz_words: vec![0; words],
            forced: false,
            signed,
        }
    }

    /// Constructs a `width`-bit value filled with `bit` in every position.
    #[must_use]
    pub fn filled(width: u32, signed: bool, bit: WaveBit4) -> Self {
        let w = width.max(1);
        let words = word_count(w);
        let (v, x) = bit.to_planes();
        let val_word = if v { u32::MAX } else { 0 };
        let xz_word = if x { u32::MAX } else { 0 };
        let mut out = Self {
            width: w,
            val_words: vec![val_word; words],
            xz_words: vec![xz_word; words],
            forced: false,
            signed,
        };
        out.mask_top();
        out
    }

    /// Constructs a `width`-bit all-`X` value.
    #[must_use]
    pub fn all_x(width: u32, signed: bool) -> Self {
        Self::filled(width, signed, WaveBit4::X)
    }

    /// Constructs a `width`-bit all-`Z` value.
    #[must_use]
    pub fn all_z(width: u32, signed: bool) -> Self {
        Self::filled(width, signed, WaveBit4::Z)
    }

    /// Constructs a known value from an unsigned `u64`.
    #[must_use]
    pub fn from_u64(width: u32, signed: bool, value: u64) -> Self {
        Self::from_u128(width, signed, u128::from(value))
    }

    /// Constructs a known value from an unsigned `u128`.
    #[must_use]
    pub fn from_u128(width: u32, signed: bool, value: u128) -> Self {
        let mut out = Self::zero(width, signed);
        for (i, word) in out.val_words.iter_mut().take(4).enumerate() {
            *word = (value >> (i * 32)) as u32;
        }
        out.mask_top();
        out
    }

    /// Constructs a known signed value from an `i64` (sign-extending if `width > 64`).
    #[must_use]
    pub fn from_i64(width: u32, signed: bool, value: i64) -> Self {
        let mut out = Self::zero(width, signed);
        let sign_fill = if value < 0 { u32::MAX } else { 0 };
        out.val_words.fill(sign_fill);
        let bits = value as u64;
        if let Some(w0) = out.val_words.get_mut(0) {
            *w0 = bits as u32;
        }
        if let Some(w1) = out.val_words.get_mut(1) {
            *w1 = (bits >> 32) as u32;
        }
        out.mask_top();
        out
    }

    /// Parses a SystemVerilog or numeric literal (`"4'b101x"`, `"8'ha5"`, `"42"`, `"0xff"`, `"'x"`, `"'z"`).
    #[must_use]
    pub fn parse_sv_literal(raw: &str) -> Option<Self> {
        let s = raw.trim().replace('_', "");
        if s.is_empty() {
            return None;
        }
        if let Some(rest) = s.strip_prefix('\'') {
            return match rest.to_ascii_lowercase().as_str() {
                "0" => Some(Self::zero(1, false)),
                "1" => Some(Self::from_u64(1, false, 1)),
                "x" => Some(Self::all_x(1, false)),
                "z" | "?" => Some(Self::all_z(1, false)),
                _ => None,
            };
        }
        if let Some((w_str, rest)) = s.split_once('\'') {
            let width = w_str.trim().parse::<u32>().ok()?.max(1);
            let mut chars = rest.chars().peekable();
            let signed = if matches!(chars.peek(), Some('s' | 'S')) {
                chars.next();
                true
            } else {
                false
            };
            let base = chars.next()?.to_ascii_lowercase();
            let digits: String = chars.collect();
            if digits.is_empty() {
                return None;
            }
            return match base {
                'b' => {
                    let mut out = Self::zero(width, signed);
                    let mut bit_idx = 0u32;
                    for ch in digits.chars().rev() {
                        let b = WaveBit4::from_char(ch)?;
                        if bit_idx < width {
                            out.set_bit(bit_idx, b);
                        }
                        bit_idx = bit_idx.saturating_add(1);
                    }
                    // IEEE 1800 §5.7.1: leftmost X/Z extends leftward.
                    if let Some(msb_ch) = digits.chars().next() {
                        let ext = match msb_ch.to_ascii_lowercase() {
                            'x' => Some(WaveBit4::X),
                            'z' | '?' => Some(WaveBit4::Z),
                            _ => None,
                        };
                        if let Some(fill) = ext {
                            for i in bit_idx..width {
                                out.set_bit(i, fill);
                            }
                        }
                    }
                    Some(out)
                }
                'o' => {
                    let mut out = Self::zero(width, signed);
                    let mut bit_idx = 0u32;
                    for ch in digits.chars().rev() {
                        match ch.to_ascii_lowercase() {
                            'x' => {
                                if bit_idx < width {
                                    for k in 0..3 {
                                        out.set_bit(bit_idx + k, WaveBit4::X);
                                    }
                                }
                            }
                            'z' | '?' => {
                                if bit_idx < width {
                                    for k in 0..3 {
                                        out.set_bit(bit_idx + k, WaveBit4::Z);
                                    }
                                }
                            }
                            oct => {
                                let triad = oct.to_digit(8)?;
                                if bit_idx < width {
                                    for k in 0..3 {
                                        let b = if (triad >> k) & 1 != 0 {
                                            WaveBit4::One
                                        } else {
                                            WaveBit4::Zero
                                        };
                                        out.set_bit(bit_idx + k, b);
                                    }
                                }
                            }
                        }
                        bit_idx = bit_idx.saturating_add(3);
                    }
                    if let Some(msb_ch) = digits.chars().next() {
                        let ext = match msb_ch.to_ascii_lowercase() {
                            'x' => Some(WaveBit4::X),
                            'z' | '?' => Some(WaveBit4::Z),
                            _ => None,
                        };
                        if let Some(fill) = ext {
                            for i in bit_idx..width {
                                out.set_bit(i, fill);
                            }
                        }
                    }
                    Some(out)
                }
                'h' => {
                    let mut out = Self::zero(width, signed);
                    let mut bit_idx = 0u32;
                    for ch in digits.chars().rev() {
                        match ch.to_ascii_lowercase() {
                            'x' => {
                                if bit_idx < width {
                                    for k in 0..4 {
                                        out.set_bit(bit_idx + k, WaveBit4::X);
                                    }
                                }
                            }
                            'z' | '?' => {
                                if bit_idx < width {
                                    for k in 0..4 {
                                        out.set_bit(bit_idx + k, WaveBit4::Z);
                                    }
                                }
                            }
                            hex => {
                                let nibble = hex.to_digit(16)?;
                                if bit_idx < width {
                                    for k in 0..4 {
                                        let b = if (nibble >> k) & 1 != 0 {
                                            WaveBit4::One
                                        } else {
                                            WaveBit4::Zero
                                        };
                                        out.set_bit(bit_idx + k, b);
                                    }
                                }
                            }
                        }
                        bit_idx = bit_idx.saturating_add(4);
                    }
                    if let Some(msb_ch) = digits.chars().next() {
                        let ext = match msb_ch.to_ascii_lowercase() {
                            'x' => Some(WaveBit4::X),
                            'z' | '?' => Some(WaveBit4::Z),
                            _ => None,
                        };
                        if let Some(fill) = ext {
                            for i in bit_idx..width {
                                out.set_bit(i, fill);
                            }
                        }
                    }
                    Some(out)
                }
                'd' => {
                    if digits.eq_ignore_ascii_case("x") {
                        return Some(Self::all_x(width, signed));
                    }
                    if digits.eq_ignore_ascii_case("z") {
                        return Some(Self::all_z(width, signed));
                    }
                    let v = digits.parse::<u128>().ok()?;
                    Some(Self::from_u128(width, signed, v))
                }
                _ => None,
            };
        }
        if let Some(hex) = s.strip_prefix("0x").or_else(|| s.strip_prefix("0X")) {
            let v = u128::from_str_radix(hex, 16).ok()?;
            return Some(Self::from_u128(64, false, v));
        }
        if let Some(neg) = s.strip_prefix('-') {
            let mag = neg.parse::<u64>().ok()?;
            if mag > (i64::MIN as u64) {
                return None;
            }
            let signed_val = (0u64.wrapping_sub(mag)) as i64;
            return Some(Self::from_i64(64, true, signed_val));
        }
        let v = s.parse::<u128>().ok()?;
        Some(Self::from_u128(64, false, v))
    }

    /// Parses a VCD or FST MSB-first bit string into a `width`-bit [`WaveValue`] using
    /// IEEE 1364-2005 §18.2.1 Table 18-1 left-extension (`0`/`1` -> `0`, `x` -> `X`, `z` -> `Z`).
    #[must_use]
    pub fn from_vcd_bits(width: u32, bits: &str) -> Self {
        let w = width.max(1);
        let mut out = Self::zero(w, false);
        let trimmed = bits.trim();
        if trimmed.is_empty() {
            return Self::all_x(w, false);
        }

        let mut bit_idx = 0u32;
        for ch in trimmed.chars().rev() {
            if bit_idx >= w {
                break;
            }
            let b = WaveBit4::from_char(ch).unwrap_or(WaveBit4::X);
            out.set_bit(bit_idx, b);
            bit_idx += 1;
        }

        if bit_idx < w {
            let ext = match trimmed.chars().next() {
                Some('x' | 'X' | 'u' | 'U' | 'w' | 'W' | '-' | '?') => WaveBit4::X,
                Some('z' | 'Z') => WaveBit4::Z,
                _ => WaveBit4::Zero,
            };
            if ext != WaveBit4::Zero {
                let mut i = bit_idx;
                while i < w && (i % 32) != 0 {
                    out.set_bit(i, ext);
                    i += 1;
                }
                if i < w {
                    let start_word = (i / 32) as usize;
                    let (v, x) = ext.to_planes();
                    let val_word = if v { u32::MAX } else { 0 };
                    let xz_word = if x { u32::MAX } else { 0 };
                    out.val_words[start_word..].fill(val_word);
                    out.xz_words[start_word..].fill(xz_word);
                    out.mask_top();
                }
            }
        }
        out
    }

    /// Vector bit width.
    #[must_use]
    pub const fn width(&self) -> u32 {
        self.width
    }

    /// Planar `val` words (`bit = 1` for `One` and `Z`).
    #[must_use]
    pub fn val_words(&self) -> &[u32] {
        &self.val_words
    }

    /// Planar `xz` words (`bit = 1` for `X` and `Z`).
    #[must_use]
    pub fn xz_words(&self) -> &[u32] {
        &self.xz_words
    }

    /// True if this value was overridden by a procedural `force`.
    #[must_use]
    pub const fn is_forced(&self) -> bool {
        self.forced
    }

    /// True if the signal is marked signed.
    #[must_use]
    pub const fn is_signed(&self) -> bool {
        self.signed
    }

    /// Returns a copy with `forced` set to the given flag.
    #[must_use]
    pub fn with_forced(mut self, forced: bool) -> Self {
        self.forced = forced;
        self
    }

    /// Returns a copy with `signed` set to the given flag.
    #[must_use]
    pub fn with_signed(mut self, signed: bool) -> Self {
        self.signed = signed;
        self
    }

    /// Reads bit `idx` (`0` = LSB). Out-of-range indices return [`WaveBit4::Zero`].
    #[must_use]
    pub fn bit(&self, idx: u32) -> WaveBit4 {
        if idx >= self.width {
            return WaveBit4::Zero;
        }
        let wi = (idx / 32) as usize;
        let bi = idx % 32;
        let v = self
            .val_words
            .get(wi)
            .is_some_and(|word| ((word >> bi) & 1) != 0);
        let x = self
            .xz_words
            .get(wi)
            .is_some_and(|word| ((word >> bi) & 1) != 0);
        WaveBit4::from_planes(v, x)
    }

    /// Writes bit `idx` (`0` = LSB). No-op if `idx >= self.width`.
    pub fn set_bit(&mut self, idx: u32, bit: WaveBit4) {
        if idx >= self.width {
            return;
        }
        let wi = (idx / 32) as usize;
        let bi = idx % 32;
        let mask = 1u32 << bi;
        let (v, x) = bit.to_planes();
        if let Some(vw) = self.val_words.get_mut(wi) {
            if v {
                *vw |= mask;
            } else {
                *vw &= !mask;
            }
        }
        if let Some(xw) = self.xz_words.get_mut(wi) {
            if x {
                *xw |= mask;
            } else {
                *xw &= !mask;
            }
        }
    }

    /// Returns `true` when all bits are known (`0` or `1`, i.e. all `xz_words == 0`).
    #[must_use]
    pub fn is_known(&self) -> bool {
        self.xz_words.iter().all(|&w| w == 0)
    }

    /// Returns `true` when at least one bit is `X` (`!val & xz != 0`).
    #[must_use]
    pub fn has_x(&self) -> bool {
        self.val_words
            .iter()
            .zip(&self.xz_words)
            .any(|(&v, &x)| (!v & x) != 0)
    }

    /// Returns `true` when at least one bit is `Z` (`val & xz != 0`).
    #[must_use]
    pub fn has_z(&self) -> bool {
        self.val_words
            .iter()
            .zip(&self.xz_words)
            .any(|(&v, &x)| (v & x) != 0)
    }

    /// Total number of unknown (`X` or `Z`) bits in this vector.
    #[must_use]
    pub fn xz_bit_count(&self) -> u32 {
        self.xz_words.iter().map(|w| w.count_ones()).sum()
    }

    /// Returns ascending bit indices where the bit is `X` or `Z`, capped at `limit`.
    ///
    /// Uses word-wise `xz_words` bit iteration (`trailing_zeros`) so known values incur
    /// only an O(words) zero check.
    #[must_use]
    pub fn xz_bits(&self, limit: usize) -> Vec<u32> {
        if limit == 0 {
            return Vec::new();
        }
        let mut out = Vec::new();
        for (wi, &xw) in self.xz_words.iter().enumerate() {
            let mut rem = xw;
            let base = (wi as u32) * 32;
            while rem != 0 {
                let tz = rem.trailing_zeros();
                let bit_idx = base + tz;
                if bit_idx < self.width {
                    out.push(bit_idx);
                    if out.len() >= limit {
                        return out;
                    }
                }
                rem &= rem - 1;
            }
        }
        out
    }

    /// Coerces all `X`/`Z` bits to `0` (`val &= !xz; xz = 0`) per IEEE 1800 §6.11 2-state semantics.
    #[must_use]
    pub fn to_two_state(&self) -> Self {
        let mut val_words = self.val_words.clone();
        for (vw, &xw) in val_words.iter_mut().zip(&self.xz_words) {
            *vw &= !xw;
        }
        let xz_words = vec![0; self.xz_words.len()];
        let mut out = Self {
            width: self.width,
            val_words,
            xz_words,
            forced: self.forced,
            signed: self.signed,
        };
        out.mask_top();
        out
    }

    /// Resizes this value to `new_width` bits, consuming `self` without cloning when dimensions match.
    #[must_use]
    pub fn into_resized(self, new_width: u32, signed: bool) -> Self {
        let w = new_width.max(1);
        if w == self.width && signed == self.signed {
            return self;
        }
        self.resize(w, signed)
    }

    /// Resizes this value to `new_width` bits (zero-extending or sign-extending known values).
    #[must_use]
    pub fn resize(&self, new_width: u32, signed: bool) -> Self {
        let w = new_width.max(1);
        if w == self.width && signed == self.signed {
            return self.clone();
        }
        let mut out = Self::zero(w, signed);
        let copy_bits = self.width.min(w);
        for i in 0..copy_bits {
            out.set_bit(i, self.bit(i));
        }
        if w > self.width && signed && self.signed {
            let msb = self.bit(self.width - 1);
            for i in self.width..w {
                out.set_bit(i, msb);
            }
        }
        out.forced = self.forced;
        out.mask_top();
        out
    }

    /// Formats the vector as MSB-first binary digits (`0`, `1`, `x`, `z`).
    #[must_use]
    pub fn format_bin(&self) -> String {
        let mut s = String::with_capacity(self.width as usize);
        for i in (0..self.width).rev() {
            s.push(self.bit(i).to_char());
        }
        s
    }

    /// Formats the vector as hexadecimal (`x`/`z` for uniform unknown nibbles, `X`/`Z` for mixed).
    #[must_use]
    pub fn format_hex(&self) -> String {
        let digits = self.width.div_ceil(4);
        let mut s = String::with_capacity(digits as usize);
        for d in (0..digits).rev() {
            let base = d * 4;
            let mut val = 0u8;
            let mut has_x = false;
            let mut has_z = false;
            let mut all_x = true;
            let mut all_z = true;
            for b in 0..4 {
                let idx = base + b;
                let bit = if idx < self.width {
                    self.bit(idx)
                } else {
                    WaveBit4::Zero
                };
                match bit {
                    WaveBit4::Zero => {
                        all_x = false;
                        all_z = false;
                    }
                    WaveBit4::One => {
                        val |= 1 << b;
                        all_x = false;
                        all_z = false;
                    }
                    WaveBit4::X => {
                        has_x = true;
                        all_z = false;
                    }
                    WaveBit4::Z => {
                        has_z = true;
                        all_x = false;
                    }
                }
            }
            let ch = if has_x {
                if all_x {
                    'x'
                } else {
                    'X'
                }
            } else if has_z {
                if all_z {
                    'z'
                } else {
                    'Z'
                }
            } else {
                match val {
                    0..=9 => (b'0' + val) as char,
                    10..=15 => (b'a' + (val - 10)) as char,
                    _ => 'x',
                }
            };
            s.push(ch);
        }
        s
    }

    /// Formats the vector as a compact SystemVerilog literal (`<w>'b<bin>` or `<w>'h<hex>`).
    #[must_use]
    pub fn format_compact_sv(&self) -> String {
        let sign_tag = if self.signed { "s" } else { "" };
        if self.width <= 4 || (self.width <= 8 && self.width % 4 != 0) {
            format!(
                "{width}'{sign_tag}b{bits}",
                width = self.width,
                bits = self.format_bin()
            )
        } else {
            format!(
                "{width}'{sign_tag}h{hex}",
                width = self.width,
                hex = self.format_hex()
            )
        }
    }

    /// Converts to `u64` if `width <= 64` and all bits are known.
    #[must_use]
    pub fn to_u64(&self) -> Option<u64> {
        if self.width > 64 || !self.is_known() {
            return None;
        }
        let lo = u64::from(self.val_words.first().copied().unwrap_or(0));
        let hi = u64::from(self.val_words.get(1).copied().unwrap_or(0));
        Some(lo | (hi << 32))
    }

    /// Converts to `u128` if `width <= 128` and all bits are known.
    #[must_use]
    pub fn to_u128(&self) -> Option<u128> {
        if self.width > 128 || !self.is_known() {
            return None;
        }
        let mut acc = 0u128;
        for (i, &w) in self.val_words.iter().take(4).enumerate() {
            acc |= u128::from(w) << (i * 32);
        }
        Some(acc)
    }

    /// Emits a compact VCD bit string preserving the IEEE 1364-2005 §18.2.1 left-extension bit.
    #[must_use]
    pub fn to_vcd_bits(&self) -> String {
        if self.width == 1 {
            return self.bit(0).to_char().to_string();
        }
        let full = self.format_bin();
        let bytes = full.as_bytes();
        let Some(&first) = bytes.first() else {
            return full;
        };
        let mut start = 0;
        if first == b'0' {
            while start + 1 < bytes.len()
                && bytes[start] == b'0'
                && matches!(bytes[start + 1], b'0' | b'1')
            {
                start += 1;
            }
        } else if matches!(first, b'x' | b'z') {
            while start + 1 < bytes.len() && bytes[start + 1] == first {
                start += 1;
            }
        }
        full[start..].to_string()
    }

    #[inline]
    fn mask_top(&mut self) {
        let mask = top_word_mask(self.width);
        if let Some(last) = self.val_words.last_mut() {
            *last &= mask;
        }
        if let Some(last) = self.xz_words.last_mut() {
            *last &= mask;
        }
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn planar_encoding_matches_svrun_truth_table() {
        let mut v = WaveValue::zero(4, false);
        v.set_bit(0, WaveBit4::Zero);
        v.set_bit(1, WaveBit4::One);
        v.set_bit(2, WaveBit4::X);
        v.set_bit(3, WaveBit4::Z);

        // Bit 0: (0,0), Bit 1: (1,0), Bit 2: (0,1), Bit 3: (1,1)
        assert_eq!(v.val_words(), &[0b1010]);
        assert_eq!(v.xz_words(), &[0b1100]);
        assert!(!v.is_known());
        assert!(v.has_x());
        assert!(v.has_z());
        assert_eq!(v.xz_bit_count(), 2);
        assert_eq!(v.xz_bits(10), vec![2, 3]);
        assert_eq!(v.format_bin(), "zx10");
    }

    #[test]
    fn top_word_mask_clears_unused_bits_for_non_multiple_widths() {
        for width in [1u32, 31, 32, 33, 64, 65, 128] {
            let x = WaveValue::all_x(width, false);
            assert_eq!(x.val_words().len(), word_count(width));
            assert_eq!(x.xz_bit_count(), width);
            let last = *x.xz_words().last().unwrap();
            assert_eq!(last & !top_word_mask(width), 0);

            let z = WaveValue::all_z(width, false);
            assert_eq!(z.xz_bit_count(), width);
            let last_v = *z.val_words().last().unwrap();
            let last_x = *z.xz_words().last().unwrap();
            assert_eq!(last_v & !top_word_mask(width), 0);
            assert_eq!(last_x & !top_word_mask(width), 0);
        }
    }

    #[test]
    fn vcd_left_extension_follows_ieee_1364_table_18_1() {
        assert_eq!(WaveValue::from_vcd_bits(4, "10").format_bin(), "0010");
        assert_eq!(WaveValue::from_vcd_bits(4, "x1").format_bin(), "xxx1");
        assert_eq!(WaveValue::from_vcd_bits(4, "z1").format_bin(), "zzz1");
        assert_eq!(WaveValue::from_vcd_bits(4, "0x1").format_bin(), "00x1");
        assert_eq!(WaveValue::from_vcd_bits(4, "10101").format_bin(), "0101");
    }

    #[test]
    fn two_state_coercion_maps_xz_to_zero() {
        let v = WaveValue::parse_sv_literal("8'b10xz_1101").unwrap();
        let two = v.to_two_state();
        assert!(two.is_known());
        assert_eq!(two.format_bin(), "10001101");
    }

    #[test]
    fn parse_sv_literal_validates_discarded_digits_and_i64_min() {
        assert!(WaveValue::parse_sv_literal("2'bQ00").is_none());
        assert!(WaveValue::parse_sv_literal("4'hG0").is_none());
        assert!(WaveValue::parse_sv_literal("3'o80").is_none());

        let oct = WaveValue::parse_sv_literal("6'o75").unwrap();
        assert_eq!(oct.format_bin(), "111101");

        let min_val = WaveValue::parse_sv_literal("-9223372036854775808").unwrap();
        assert!(min_val.is_signed());
        assert_eq!(min_val.width(), 64);
        assert!(min_val.is_known());
        assert_eq!(min_val.to_u64(), Some(i64::MIN as u64));

        assert!(WaveValue::parse_sv_literal("-9223372036854775809").is_none());
    }
}
