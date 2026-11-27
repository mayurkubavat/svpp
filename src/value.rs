//! Four-state (`0`/`1`/`X`/`Z`) arbitrary-width values and flat SoA signal storage.
//!
//! # Architecture & Hardware Target Notes
//!
//! This module has **zero dependency on `svlang`** so it can be extracted verbatim
//! into a standalone `svrun-value` crate for reuse by waveform viewers, trace tools,
//! and verification harnesses.
//!
//! Values use a planar two-bit encoding across contiguous `u32` words:
//!
//! | Bit | `val` | `xz` |
//! | :--- | :---: | :---: |
//! | `0` | `0` | `0` |
//! | `1` | `1` | `0` |
//! | `X` | `0` | `1` |
//! | `Z` | `1` | `1` |
//!
//! This matches IEEE 1800 / `svlang::CVal` conventions, gives a branch-free 2-state
//! fast path whenever `xz == 0`, and maps directly to flat GPU storage buffers
//! (including zero-copy `MTLStorageModeShared` buffers on Apple Silicon M-series UMA).
//! Per-partition staging logs are aligned to 128 bytes to avoid false sharing across
//! Apple Silicon performance cores.

use std::fmt;

/// Single IEEE 1800-2023 four-state logic bit.
#[derive(Clone, Copy, Debug, PartialEq, Eq, Hash)]
pub enum Bit4 {
    /// Logic `0`.
    Zero,
    /// Logic `1`.
    One,
    /// Unknown `x`.
    X,
    /// High-impedance `z`.
    Z,
}

impl Bit4 {
    /// Decodes a bit from planar `(val, xz)` flags.
    #[inline]
    #[must_use]
    pub const fn from_planes(val: bool, xz: bool) -> Self {
        match (xz, val) {
            (false, false) => Self::Zero,
            (false, true) => Self::One,
            (true, false) => Self::X,
            (true, true) => Self::Z,
        }
    }

    /// Encodes `self` into planar `(val, xz)` flags.
    #[inline]
    #[must_use]
    pub const fn to_planes(self) -> (bool, bool) {
        match self {
            Self::Zero => (false, false),
            Self::One => (true, false),
            Self::X => (false, true),
            Self::Z => (true, true),
        }
    }

    /// Lowercase VCD / SystemVerilog character (`'0'`, `'1'`, `'x'`, `'z'`).
    #[inline]
    #[must_use]
    pub const fn to_char(self) -> char {
        match self {
            Self::Zero => '0',
            Self::One => '1',
            Self::X => 'x',
            Self::Z => 'z',
        }
    }

    /// Returns `true` when `prev -> next` constitutes an IEEE 1800-2023 §9.4.2 Table 9-2 `posedge`.
    #[inline]
    #[must_use]
    pub const fn is_posedge(prev: Self, next: Self) -> bool {
        matches!(
            (prev, next),
            (Self::Zero, Self::One | Self::X | Self::Z) | (Self::X | Self::Z, Self::One)
        )
    }

    /// Returns `true` when `prev -> next` constitutes an IEEE 1800-2023 §9.4.2 Table 9-2 `negedge`.
    #[inline]
    #[must_use]
    pub const fn is_negedge(prev: Self, next: Self) -> bool {
        matches!(
            (prev, next),
            (Self::One, Self::Zero | Self::X | Self::Z) | (Self::X | Self::Z, Self::Zero)
        )
    }
}

/// Number of 32-bit words needed to hold `width` bits (at least 1).
#[inline]
#[must_use]
pub const fn word_count(width: u32) -> usize {
    let w = if width == 0 { 1 } else { width };
    w.div_ceil(32) as usize
}

/// Bit mask for the most-significant 32-bit word of a `width`-bit vector.
#[inline]
#[must_use]
pub const fn top_word_mask(width: u32) -> u32 {
    let rem = width % 32;
    if rem == 0 {
        u32::MAX
    } else {
        (1u32 << rem) - 1
    }
}

/// Arbitrary-width four-state SystemVerilog integral value backed by planar `u32` words.
#[derive(Clone, Debug, PartialEq, Eq, Hash)]
pub struct Logic4 {
    width: u32,
    signed: bool,
    val: Vec<u32>,
    xz: Vec<u32>,
}

impl Logic4 {
    /// Creates a known zero value of `width` bits (`width >= 1`).
    #[must_use]
    pub fn zero(width: u32, signed: bool) -> Self {
        let w = width.max(1);
        let n = word_count(w);
        Self {
            width: w,
            signed,
            val: vec![0; n],
            xz: vec![0; n],
        }
    }

    /// Creates a value with every bit set to `bit`.
    #[must_use]
    pub fn filled(width: u32, signed: bool, bit: Bit4) -> Self {
        let w = width.max(1);
        let n = word_count(w);
        let (v, x) = bit.to_planes();
        let vw = if v { u32::MAX } else { 0 };
        let xw = if x { u32::MAX } else { 0 };
        let mut out = Self {
            width: w,
            signed,
            val: vec![vw; n],
            xz: vec![xw; n],
        };
        out.mask_top();
        out
    }

    /// Creates an all-`X` value of `width` bits (default 4-state variable initialization).
    #[must_use]
    pub fn all_x(width: u32, signed: bool) -> Self {
        Self::filled(width, signed, Bit4::X)
    }

    /// Creates an all-`Z` value of `width` bits (default undriven net value).
    #[must_use]
    pub fn all_z(width: u32, signed: bool) -> Self {
        Self::filled(width, signed, Bit4::Z)
    }

    /// Creates a 1-bit unsigned boolean value.
    #[must_use]
    pub fn from_bool(b: bool) -> Self {
        Self::from_u64(1, false, u64::from(b))
    }

    /// Creates a known value from a `u64`, zero-extending or truncating to `width` bits.
    #[must_use]
    pub fn from_u64(width: u32, signed: bool, value: u64) -> Self {
        let mut out = Self::zero(width, signed);
        out.val[0] = value as u32;
        if out.val.len() > 1 {
            out.val[1] = (value >> 32) as u32;
        }
        out.mask_top();
        out
    }

    /// Creates a known signed value from an `i64`, sign-extending to `width` bits.
    #[must_use]
    pub fn from_i64(width: u32, signed: bool, value: i64) -> Self {
        let mut out = Self::from_u64(width, signed, value as u64);
        if value < 0 {
            for word in out.val.iter_mut().skip(2) {
                *word = u32::MAX;
            }
            out.mask_top();
        }
        out
    }

    /// Constructs a [`Logic4`] directly from planar `(val, xz)` word slices.
    #[must_use]
    pub fn from_planes(width: u32, signed: bool, val: Vec<u32>, xz: Vec<u32>) -> Self {
        let w = width.max(1);
        let n = word_count(w);
        let mut v = val;
        let mut x = xz;
        v.resize(n, 0);
        x.resize(n, 0);
        let mut out = Self {
            width: w,
            signed,
            val: v,
            xz: x,
        };
        out.mask_top();
        out
    }

    /// Bit width (`>= 1`).
    #[inline]
    #[must_use]
    pub const fn width(&self) -> u32 {
        self.width
    }

    /// Whether arithmetic and relational comparisons treat this vector as signed.
    #[inline]
    #[must_use]
    pub const fn is_signed(&self) -> bool {
        self.signed
    }

    /// Planar value words (LSB in `val_words()[0] & 1`).
    #[inline]
    #[must_use]
    pub fn val_words(&self) -> &[u32] {
        &self.val
    }

    /// Planar unknown-mask words (`1` where bit is `X` or `Z`).
    #[inline]
    #[must_use]
    pub fn xz_words(&self) -> &[u32] {
        &self.xz
    }

    /// Returns `true` when every bit is known (`0` or `1`, no `X`/`Z`).
    #[inline]
    #[must_use]
    pub fn is_known(&self) -> bool {
        self.xz.iter().all(|&w| w == 0)
    }

    /// Reads bit `idx` (`0` = LSB). Out-of-range bits return [`Bit4::Zero`].
    #[inline]
    #[must_use]
    pub fn bit(&self, idx: u32) -> Bit4 {
        if idx >= self.width {
            return Bit4::Zero;
        }
        let wi = (idx / 32) as usize;
        let bi = idx % 32;
        let v = (self.val[wi] >> bi) & 1 != 0;
        let x = (self.xz[wi] >> bi) & 1 != 0;
        Bit4::from_planes(v, x)
    }

    /// Sets bit `idx` (`0` = LSB); ignores out-of-range indices.
    #[inline]
    pub fn set_bit(&mut self, idx: u32, bit: Bit4) {
        if idx >= self.width {
            return;
        }
        let wi = (idx / 32) as usize;
        let bi = idx % 32;
        let mask = 1u32 << bi;
        let (v, x) = bit.to_planes();
        if v {
            self.val[wi] |= mask;
        } else {
            self.val[wi] &= !mask;
        }
        if x {
            self.xz[wi] |= mask;
        } else {
            self.xz[wi] &= !mask;
        }
    }

    /// Collapses `X` and `Z` bits to `0` (2-state coercion per IEEE 1800-2023 §6.11).
    #[must_use]
    pub fn to_two_state(&self) -> Self {
        let mut out = self.clone();
        for (v, x) in out.val.iter_mut().zip(out.xz.iter_mut()) {
            *v &= !*x;
            *x = 0;
        }
        out
    }

    /// Returns the unsigned value as `u64` when known and fitting in 64 bits.
    #[must_use]
    pub fn to_u64(&self) -> Option<u64> {
        if !self.is_known() {
            return None;
        }
        for &w in self.val.iter().skip(2) {
            if w != 0 {
                return None;
            }
        }
        let lo = u64::from(self.val[0]);
        let hi = self.val.get(1).copied().map_or(0, u64::from);
        Some(lo | (hi << 32))
    }

    /// Returns the value as `u128` when known and fitting in 128 bits.
    #[must_use]
    pub fn to_u128(&self) -> Option<u128> {
        if !self.is_known() {
            return None;
        }
        for &w in self.val.iter().skip(4) {
            if w != 0 {
                return None;
            }
        }
        let mut acc = 0u128;
        for (i, &w) in self.val.iter().take(4).enumerate() {
            acc |= u128::from(w) << (i * 32);
        }
        Some(acc)
    }

    /// Returns the signed two's-complement value as `i128` when known and `width <= 128`.
    #[must_use]
    pub fn to_i128(&self) -> Option<i128> {
        if !self.is_known() || self.width > 128 {
            return None;
        }
        let raw = self.to_u128()?;
        if !self.signed || self.width == 128 {
            return Some(raw as i128);
        }
        let sign_bit = 1u128 << (self.width - 1);
        if raw & sign_bit != 0 {
            let ext_mask = !((1u128 << self.width) - 1);
            Some((raw | ext_mask) as i128)
        } else {
            Some(raw as i128)
        }
    }

    /// IEEE 1800-2023 §12.4 truthiness: `true` iff at least one bit is a known `1`.
    #[must_use]
    pub fn is_truthy(&self) -> bool {
        self.val
            .iter()
            .zip(self.xz.iter())
            .any(|(&v, &x)| (v & !x) != 0)
    }

    /// IEEE 1800 logical reduction (`Some(true)` if any known `1`, `Some(false)` if all known `0`, `None` otherwise).
    #[must_use]
    pub fn truth_4state(&self) -> Option<bool> {
        if self.is_truthy() {
            Some(true)
        } else if self.is_known() {
            Some(false)
        } else {
            None
        }
    }

    /// Resizes `self` to `new_width` bits (sign-extending if `sign_extend` is `true`).
    #[must_use]
    pub fn resize(&self, new_width: u32, sign_extend: bool) -> Self {
        let nw = new_width.max(1);
        if nw == self.width {
            return Self {
                width: nw,
                signed: self.signed,
                val: self.val.clone(),
                xz: self.xz.clone(),
            };
        }
        let n = word_count(nw);
        let mut val = vec![0u32; n];
        let mut xz = vec![0u32; n];
        let copy_words = self.val.len().min(n);
        val[..copy_words].copy_from_slice(&self.val[..copy_words]);
        xz[..copy_words].copy_from_slice(&self.xz[..copy_words]);

        if nw > self.width && sign_extend {
            let msb = self.bit(self.width - 1);
            if msb != Bit4::Zero {
                let mut out = Self {
                    width: nw,
                    signed: self.signed,
                    val,
                    xz,
                };
                for idx in self.width..nw {
                    out.set_bit(idx, msb);
                }
                out.mask_top();
                return out;
            }
        }
        let mut out = Self {
            width: nw,
            signed: self.signed,
            val,
            xz,
        };
        out.mask_top();
        out
    }

    /// Changes signedness metadata without altering bits.
    #[must_use]
    pub fn with_signed(&self, signed: bool) -> Self {
        let mut out = self.clone();
        out.signed = signed;
        out
    }

    /// Extracts `slice_width` bits starting at LSB offset `lo`. Out-of-bounds bits read as `X`.
    #[must_use]
    pub fn slice(&self, lo: u32, slice_width: u32) -> Self {
        let sw = slice_width.max(1);
        let mut out = Self::zero(sw, false);
        for i in 0..sw {
            let src = lo.saturating_add(i);
            let b = if src < self.width {
                self.bit(src)
            } else {
                Bit4::X
            };
            out.set_bit(i, b);
        }
        out
    }

    /// Writes `rhs` into bits `[lo .. lo + slice_width)` of `self`.
    pub fn write_slice(&mut self, lo: u32, slice_width: u32, rhs: &Self) {
        for i in 0..slice_width {
            let dst = lo.saturating_add(i);
            if dst >= self.width {
                break;
            }
            let b = if i < rhs.width {
                rhs.bit(i)
            } else {
                Bit4::Zero
            };
            self.set_bit(dst, b);
        }
    }

    /// Concatenates slices in MSB-to-LSB order (`{parts[0], parts[1], ...}`).
    #[must_use]
    pub fn concat(parts: &[Self]) -> Self {
        let total: u32 = parts.iter().map(Self::width).sum::<u32>().max(1);
        let mut out = Self::zero(total, false);
        let mut cursor = total;
        for part in parts {
            cursor -= part.width;
            for i in 0..part.width {
                out.set_bit(cursor + i, part.bit(i));
            }
        }
        out
    }

    /// Replicates `self` `count` times (`{count{self}}`).
    #[must_use]
    pub fn replicate(&self, count: u32) -> Self {
        if count == 0 {
            return Self::zero(1, false);
        }
        let total = self.width.saturating_mul(count).max(1);
        let mut out = Self::zero(total, false);
        for rep in 0..count {
            let base = rep * self.width;
            for i in 0..self.width {
                out.set_bit(base + i, self.bit(i));
            }
        }
        out
    }

    /// Bitwise NOT (`~a`, IEEE 1800-2023 §11.4.10).
    #[must_use]
    pub fn bit_not(&self) -> Self {
        let mut out = Self::zero(self.width, self.signed);
        for i in 0..self.val.len() {
            let x = self.xz[i];
            out.val[i] = (!self.val[i]) & !x;
            out.xz[i] = x;
        }
        out.mask_top();
        out
    }

    /// Logical NOT (`!a`, IEEE 1800-2023 §11.4.7).
    #[must_use]
    pub fn log_not(&self) -> Self {
        match self.truth_4state() {
            Some(true) => Self::from_bool(false),
            Some(false) => Self::from_bool(true),
            None => Self::all_x(1, false),
        }
    }

    /// Unary two's-complement negation (`-a`).
    #[must_use]
    pub fn neg(&self) -> Self {
        if !self.is_known() {
            return Self::all_x(self.width, self.signed);
        }
        Self::zero(self.width, self.signed).sub(self)
    }

    /// Bitwise AND (`a & b`, IEEE 1800-2023 Table 11-10: `0 & X == 0`).
    #[must_use]
    pub fn bit_and(&self, rhs: &Self) -> Self {
        let (a, b, w, s) = Self::align_pair(self, rhs);
        let mut out = Self::zero(w, s);
        for i in 0..a.val.len() {
            let a1 = a.val[i] & !a.xz[i];
            let b1 = b.val[i] & !b.xz[i];
            let a0 = !a.val[i] & !a.xz[i];
            let b0 = !b.val[i] & !b.xz[i];
            let known_zero = a0 | b0;
            let known_one = a1 & b1;
            out.val[i] = known_one;
            out.xz[i] = !(known_zero | known_one);
        }
        out.mask_top();
        out
    }

    /// Bitwise OR (`a | b`, IEEE 1800-2023 Table 11-11: `1 | X == 1`).
    #[must_use]
    pub fn bit_or(&self, rhs: &Self) -> Self {
        let (a, b, w, s) = Self::align_pair(self, rhs);
        let mut out = Self::zero(w, s);
        for i in 0..a.val.len() {
            let a1 = a.val[i] & !a.xz[i];
            let b1 = b.val[i] & !b.xz[i];
            let a0 = !a.val[i] & !a.xz[i];
            let b0 = !b.val[i] & !b.xz[i];
            let known_one = a1 | b1;
            let known_zero = a0 & b0;
            out.val[i] = known_one;
            out.xz[i] = !(known_zero | known_one);
        }
        out.mask_top();
        out
    }

    /// Bitwise XOR (`a ^ b`, IEEE 1800-2023 Table 11-12).
    #[must_use]
    pub fn bit_xor(&self, rhs: &Self) -> Self {
        let (a, b, w, s) = Self::align_pair(self, rhs);
        let mut out = Self::zero(w, s);
        for i in 0..a.val.len() {
            let unk = a.xz[i] | b.xz[i];
            out.val[i] = (a.val[i] ^ b.val[i]) & !unk;
            out.xz[i] = unk;
        }
        out.mask_top();
        out
    }

    /// Bitwise XNOR (`a ~^ b`).
    #[must_use]
    pub fn bit_xnor(&self, rhs: &Self) -> Self {
        self.bit_xor(rhs).bit_not()
    }

    /// Reduction AND (`&a`).
    #[must_use]
    pub fn red_and(&self) -> Self {
        let mut any_unk = false;
        for i in 0..self.width {
            match self.bit(i) {
                Bit4::Zero => return Self::from_bool(false),
                Bit4::One => {}
                Bit4::X | Bit4::Z => any_unk = true,
            }
        }
        if any_unk {
            Self::all_x(1, false)
        } else {
            Self::from_bool(true)
        }
    }

    /// Reduction OR (`|a`).
    #[must_use]
    pub fn red_or(&self) -> Self {
        let mut any_unk = false;
        for i in 0..self.width {
            match self.bit(i) {
                Bit4::One => return Self::from_bool(true),
                Bit4::Zero => {}
                Bit4::X | Bit4::Z => any_unk = true,
            }
        }
        if any_unk {
            Self::all_x(1, false)
        } else {
            Self::from_bool(false)
        }
    }

    /// Reduction XOR (`^a`).
    #[must_use]
    pub fn red_xor(&self) -> Self {
        if !self.is_known() {
            return Self::all_x(1, false);
        }
        let ones: u32 = self.val.iter().map(|w| w.count_ones()).sum();
        Self::from_bool(ones & 1 != 0)
    }

    /// Logical AND (`a && b`, IEEE 1800-2023 §11.4.7).
    #[must_use]
    pub fn log_and(&self, rhs: &Self) -> Self {
        match (self.truth_4state(), rhs.truth_4state()) {
            (Some(false), _) | (_, Some(false)) => Self::from_bool(false),
            (Some(true), Some(true)) => Self::from_bool(true),
            _ => Self::all_x(1, false),
        }
    }

    /// Logical OR (`a || b`, IEEE 1800-2023 §11.4.7).
    #[must_use]
    pub fn log_or(&self, rhs: &Self) -> Self {
        match (self.truth_4state(), rhs.truth_4state()) {
            (Some(true), _) | (_, Some(true)) => Self::from_bool(true),
            (Some(false), Some(false)) => Self::from_bool(false),
            _ => Self::all_x(1, false),
        }
    }

    /// Wrapping addition (`a + b`, IEEE 1800-2023 §11.4.3: any X/Z produces all-X).
    #[must_use]
    pub fn add(&self, rhs: &Self) -> Self {
        let (a, b, w, s) = Self::align_pair(self, rhs);
        if !a.is_known() || !b.is_known() {
            return Self::all_x(w, s);
        }
        let mut out = Self::zero(w, s);
        let mut carry = 0u64;
        for i in 0..a.val.len() {
            let sum = u64::from(a.val[i]) + u64::from(b.val[i]) + carry;
            out.val[i] = sum as u32;
            carry = sum >> 32;
        }
        out.mask_top();
        out
    }

    /// Wrapping subtraction (`a - b`, IEEE 1800-2023 §11.4.3).
    #[must_use]
    pub fn sub(&self, rhs: &Self) -> Self {
        let (a, b, w, s) = Self::align_pair(self, rhs);
        if !a.is_known() || !b.is_known() {
            return Self::all_x(w, s);
        }
        let mut out = Self::zero(w, s);
        let mut borrow = 0u64;
        for i in 0..a.val.len() {
            let av = u64::from(a.val[i]);
            let bv = u64::from(b.val[i]) + borrow;
            let diff = av.wrapping_sub(bv);
            out.val[i] = diff as u32;
            borrow = u64::from(av < bv);
        }
        out.mask_top();
        out
    }

    /// Wrapping multiplication (`a * b`, IEEE 1800-2023 §11.4.3).
    #[must_use]
    pub fn mul(&self, rhs: &Self) -> Self {
        let (a, b, w, s) = Self::align_pair(self, rhs);
        if !a.is_known() || !b.is_known() {
            return Self::all_x(w, s);
        }
        let words = a.val.len();
        let mut out = Self::zero(w, s);
        for i in 0..words {
            let mut carry = 0u64;
            for j in 0..(words - i) {
                let prod =
                    u64::from(a.val[i]) * u64::from(b.val[j]) + u64::from(out.val[i + j]) + carry;
                out.val[i + j] = prod as u32;
                carry = prod >> 32;
            }
        }
        out.mask_top();
        out
    }

    /// Integer division (`a / b`; division by zero or X/Z yields all-X).
    #[must_use]
    pub fn div(&self, rhs: &Self) -> Self {
        let (a, b, w, s) = Self::align_pair(self, rhs);
        if !a.is_known() || !b.is_known() {
            return Self::all_x(w, s);
        }
        if s {
            let (Some(av), Some(bv)) = (a.to_i128(), b.to_i128()) else {
                return Self::all_x(w, s);
            };
            if bv == 0 {
                return Self::all_x(w, s);
            }
            Self::from_u128(w, s, av.wrapping_div(bv) as u128)
        } else {
            let (Some(av), Some(bv)) = (a.to_u128(), b.to_u128()) else {
                return Self::all_x(w, s);
            };
            if bv == 0 {
                return Self::all_x(w, s);
            }
            Self::from_u128(w, s, av / bv)
        }
    }

    /// Integer remainder (`a % b`; modulo by zero or X/Z yields all-X).
    #[must_use]
    pub fn rem(&self, rhs: &Self) -> Self {
        let (a, b, w, s) = Self::align_pair(self, rhs);
        if !a.is_known() || !b.is_known() {
            return Self::all_x(w, s);
        }
        if s {
            let (Some(av), Some(bv)) = (a.to_i128(), b.to_i128()) else {
                return Self::all_x(w, s);
            };
            if bv == 0 {
                return Self::all_x(w, s);
            }
            Self::from_u128(w, s, av.wrapping_rem(bv) as u128)
        } else {
            let (Some(av), Some(bv)) = (a.to_u128(), b.to_u128()) else {
                return Self::all_x(w, s);
            };
            if bv == 0 {
                return Self::all_x(w, s);
            }
            Self::from_u128(w, s, av % bv)
        }
    }

    /// Left shift (`a << sh`, IEEE 1800-2023 §11.4.10).
    #[must_use]
    pub fn shl(&self, shift: &Self) -> Self {
        if !shift.is_known() {
            return Self::all_x(self.width, self.signed);
        }
        let Some(amt) = shift.to_u64() else {
            return Self::zero(self.width, self.signed);
        };
        if amt >= u64::from(self.width) {
            return Self::zero(self.width, self.signed);
        }
        let sh = amt as u32;
        let mut out = Self::zero(self.width, self.signed);
        for i in sh..self.width {
            out.set_bit(i, self.bit(i - sh));
        }
        out
    }

    /// Logical right shift (`a >> sh`).
    #[must_use]
    pub fn lshr(&self, shift: &Self) -> Self {
        self.shr_impl(shift, false)
    }

    /// Arithmetic right shift (`a >>> sh`: sign-fills when `self.signed`).
    #[must_use]
    pub fn ashr(&self, shift: &Self) -> Self {
        self.shr_impl(shift, self.signed)
    }

    fn shr_impl(&self, shift: &Self, arith: bool) -> Self {
        if !shift.is_known() {
            return Self::all_x(self.width, self.signed);
        }
        let fill = if arith {
            self.bit(self.width - 1)
        } else {
            Bit4::Zero
        };
        let Some(amt) = shift.to_u64() else {
            return Self::filled(self.width, self.signed, fill);
        };
        if amt >= u64::from(self.width) {
            return Self::filled(self.width, self.signed, fill);
        }
        let sh = amt as u32;
        let mut out = Self::filled(self.width, self.signed, fill);
        for i in 0..(self.width - sh) {
            out.set_bit(i, self.bit(i + sh));
        }
        out
    }

    /// Logical equality (`a == b`, IEEE 1800-2023 §11.4.5).
    #[must_use]
    pub fn log_eq(&self, rhs: &Self) -> Self {
        let (a, b, _, _) = Self::align_pair(self, rhs);
        let mut any_unk = false;
        for i in 0..a.val.len() {
            let known_both = !(a.xz[i] | b.xz[i]);
            if ((a.val[i] ^ b.val[i]) & known_both) != 0 {
                return Self::from_bool(false);
            }
            if (a.xz[i] | b.xz[i]) != 0 {
                any_unk = true;
            }
        }
        if any_unk {
            Self::all_x(1, false)
        } else {
            Self::from_bool(true)
        }
    }

    /// Case equality (`a === b`, exact 4-state bitwise identity, never returns X).
    #[must_use]
    pub fn case_eq(&self, rhs: &Self) -> Self {
        let (a, b, _, _) = Self::align_pair(self, rhs);
        Self::from_bool(a.val == b.val && a.xz == b.xz)
    }

    /// Wildcard equality (`a ==? b`, IEEE 1800-2023 §11.4.6: RHS X/Z act as don't-care).
    #[must_use]
    pub fn wild_eq(&self, rhs: &Self) -> Self {
        let (a, b, _, _) = Self::align_pair(self, rhs);
        let mut any_lhs_unk = false;
        for i in 0..a.val.len() {
            let care = !b.xz[i];
            let lhs_known_care = care & !a.xz[i];
            if ((a.val[i] ^ b.val[i]) & lhs_known_care) != 0 {
                return Self::from_bool(false);
            }
            if (a.xz[i] & care) != 0 {
                any_lhs_unk = true;
            }
        }
        if any_lhs_unk {
            Self::all_x(1, false)
        } else {
            Self::from_bool(true)
        }
    }

    /// Relational comparison (`<`, `<=`, `>`, `>=`, IEEE 1800-2023 §11.4.4).
    #[must_use]
    pub fn cmp_ord(&self, rhs: &Self) -> Option<std::cmp::Ordering> {
        let (a, b, w, s) = Self::align_pair(self, rhs);
        if !a.is_known() || !b.is_known() {
            return None;
        }
        if s {
            let a_neg = a.bit(w - 1) == Bit4::One;
            let b_neg = b.bit(w - 1) == Bit4::One;
            if a_neg != b_neg {
                return Some(if a_neg {
                    std::cmp::Ordering::Less
                } else {
                    std::cmp::Ordering::Greater
                });
            }
        }
        for i in (0..a.val.len()).rev() {
            if a.val[i] != b.val[i] {
                return Some(a.val[i].cmp(&b.val[i]));
            }
        }
        Some(std::cmp::Ordering::Equal)
    }

    /// Formats the vector as binary (`%b`).
    #[must_use]
    pub fn format_bin(&self) -> String {
        let mut s = String::with_capacity(self.width as usize);
        for i in (0..self.width).rev() {
            s.push(self.bit(i).to_char());
        }
        s
    }

    /// Formats the vector as lowercase hexadecimal (`%h`/`%x`).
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
                    Bit4::Zero
                };
                match bit {
                    Bit4::Zero => {
                        all_x = false;
                        all_z = false;
                    }
                    Bit4::One => {
                        val |= 1 << b;
                        all_x = false;
                        all_z = false;
                    }
                    Bit4::X => {
                        has_x = true;
                        all_z = false;
                    }
                    Bit4::Z => {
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

    /// Formats the vector as decimal (`%d`/`%0d`).
    #[must_use]
    pub fn format_dec(&self) -> String {
        if !self.is_known() {
            let all_z = (0..self.width).all(|i| self.bit(i) == Bit4::Z);
            return if all_z {
                "z".to_string()
            } else {
                "x".to_string()
            };
        }
        if self.signed {
            if let Some(v) = self.to_i128() {
                return v.to_string();
            }
        } else if let Some(v) = self.to_u128() {
            return v.to_string();
        }
        // Fallback for >128-bit known unsigned values: decimal via repeated divmod 10.
        let mut words = self.val.clone();
        let mut digits = Vec::new();
        loop {
            let mut rem = 0u64;
            let mut nonzero = false;
            for w in words.iter_mut().rev() {
                let cur = (rem << 32) | u64::from(*w);
                let q = cur / 10;
                rem = cur % 10;
                *w = q as u32;
                if q != 0 {
                    nonzero = true;
                }
            }
            digits.push((b'0' + rem as u8) as char);
            if !nonzero {
                break;
            }
        }
        digits.into_iter().rev().collect()
    }

    /// Compact VCD bit-vector string (without leading `b` or trailing identifier).
    #[must_use]
    pub fn to_vcd_bits(&self) -> String {
        if self.width == 1 {
            return self.bit(0).to_char().to_string();
        }
        let full = self.format_bin();
        let bytes = full.as_bytes();
        let first = bytes[0];
        let mut start = 0;
        while start + 1 < bytes.len() && bytes[start] == first && first != b'1' {
            start += 1;
        }
        full[start..].to_string()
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
                "1" => Some(Self::from_bool(true)),
                "x" => Some(Self::all_x(1, false)),
                "z" => Some(Self::all_z(1, false)),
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
                        if bit_idx >= width {
                            break;
                        }
                        let b = match ch.to_ascii_lowercase() {
                            '0' => Bit4::Zero,
                            '1' => Bit4::One,
                            'x' => Bit4::X,
                            'z' | '?' => Bit4::Z,
                            _ => return None,
                        };
                        out.set_bit(bit_idx, b);
                        bit_idx += 1;
                    }
                    // IEEE 1800 §5.7.1: MSB X/Z extends leftward.
                    if let Some(msb_ch) = digits.chars().next() {
                        let ext = match msb_ch.to_ascii_lowercase() {
                            'x' => Some(Bit4::X),
                            'z' | '?' => Some(Bit4::Z),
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
                        if bit_idx >= width {
                            break;
                        }
                        match ch.to_ascii_lowercase() {
                            'x' => {
                                for k in 0..4 {
                                    out.set_bit(bit_idx + k, Bit4::X);
                                }
                            }
                            'z' | '?' => {
                                for k in 0..4 {
                                    out.set_bit(bit_idx + k, Bit4::Z);
                                }
                            }
                            hex => {
                                let nibble = hex.to_digit(16)?;
                                for k in 0..4 {
                                    let b = if (nibble >> k) & 1 != 0 {
                                        Bit4::One
                                    } else {
                                        Bit4::Zero
                                    };
                                    out.set_bit(bit_idx + k, b);
                                }
                            }
                        }
                        bit_idx += 4;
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
            let v = neg.parse::<i64>().ok()?;
            return Some(Self::from_i64(64, true, -v));
        }
        let v = s.parse::<u128>().ok()?;
        Some(Self::from_u128(64, false, v))
    }

    fn from_u128(width: u32, signed: bool, value: u128) -> Self {
        let mut out = Self::zero(width, signed);
        for (i, w) in out.val.iter_mut().take(4).enumerate() {
            *w = (value >> (i * 32)) as u32;
        }
        out.mask_top();
        out
    }

    fn align_pair(a: &Self, b: &Self) -> (Self, Self, u32, bool) {
        let w = a.width.max(b.width);
        let s = a.signed && b.signed;
        (
            a.resize(w, s).with_signed(s),
            b.resize(w, s).with_signed(s),
            w,
            s,
        )
    }

    #[inline]
    fn mask_top(&mut self) {
        if let Some(last) = self.val.last_mut() {
            *last &= top_word_mask(self.width);
        }
        if let Some(last) = self.xz.last_mut() {
            *last &= top_word_mask(self.width);
        }
    }
}

impl fmt::Display for Logic4 {
    fn fmt(&self, f: &mut fmt::Formatter<'_>) -> fmt::Result {
        write!(f, "{}'b{}", self.width, self.format_bin())
    }
}

/// Memory layout descriptor for one signal inside a flat [`StateBuffer`].
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct SignalLayout {
    /// Word offset into `StateBuffer::val_words` and `StateBuffer::xz_words`.
    pub offset: usize,
    /// Number of 32-bit words occupied (`word_count(width)`).
    pub word_len: usize,
    /// Signal bit width (`>= 1`).
    pub width: u32,
    /// Signedness flag.
    pub signed: bool,
    /// Four-state (`logic`/`wire`) vs two-state (`bit`/`int`).
    pub four_state: bool,
}

/// Flat Structure-of-Arrays (SoA) four-state signal arena with orthogonal `force` planes.
///
/// All signal values live in contiguous `u32` arrays (`val_words`, `xz_words`, plus
/// `force_mask`, `force_val`, `force_xz`), enabling zero-pointer-chasing CPU evaluation,
/// direct zero-copy mapping onto GPU storage buffers (e.g., Apple Silicon
/// `MTLStorageModeShared` / `wgpu`), and future zero-copy `svrun-sc` C++17 bindings.
#[derive(Clone, Debug, Default, PartialEq, Eq)]
pub struct StateBuffer {
    layouts: Vec<SignalLayout>,
    val_words: Vec<u32>,
    xz_words: Vec<u32>,
    force_mask: Vec<u32>,
    force_val: Vec<u32>,
    force_xz: Vec<u32>,
}

impl StateBuffer {
    /// Allocates a new [`StateBuffer`] initialized with the given signal specs
    /// `(width, signed, four_state, initial_value)`.
    #[must_use]
    pub fn from_inits(specs: &[(u32, bool, bool, Logic4)]) -> Self {
        let mut layouts = Vec::with_capacity(specs.len());
        let mut total_words = 0usize;
        for &(width, signed, four_state, _) in specs {
            let w = width.max(1);
            let word_len = word_count(w);
            layouts.push(SignalLayout {
                offset: total_words,
                word_len,
                width: w,
                signed,
                four_state,
            });
            total_words += word_len;
        }
        let mut buf = Self {
            layouts,
            val_words: vec![0; total_words],
            xz_words: vec![0; total_words],
            force_mask: vec![0; total_words],
            force_val: vec![0; total_words],
            force_xz: vec![0; total_words],
        };
        for (idx, (_, _, _, init)) in specs.iter().enumerate() {
            let _ = buf.write(idx, init);
        }
        buf
    }

    /// Number of signals stored in this buffer.
    #[inline]
    #[must_use]
    pub fn len(&self) -> usize {
        self.layouts.len()
    }

    /// Returns `true` if no signals are stored.
    #[inline]
    #[must_use]
    pub fn is_empty(&self) -> bool {
        self.layouts.is_empty()
    }

    /// Layout metadata for signal index `sig`.
    #[inline]
    #[must_use]
    pub fn layout(&self, sig: usize) -> Option<SignalLayout> {
        self.layouts.get(sig).copied()
    }

    /// Contiguous planar value-word slice (for SIMD or GPU buffer upload).
    #[inline]
    #[must_use]
    pub fn val_words(&self) -> &[u32] {
        &self.val_words
    }

    /// Contiguous planar unknown-mask word slice (for SIMD or GPU buffer upload).
    #[inline]
    #[must_use]
    pub fn xz_words(&self) -> &[u32] {
        &self.xz_words
    }

    /// Contiguous planar force-mask word slice (`1` where a force overrides the driven value).
    #[inline]
    #[must_use]
    pub fn force_mask_words(&self) -> &[u32] {
        &self.force_mask
    }

    /// Returns `true` when signal `sig` currently has any `X` or `Z` bit (effective value).
    ///
    /// Used by `TraceIndex` X-birth detection and future SV→SC 4-state boundary guards.
    #[must_use]
    pub fn has_unknown(&self, sig: usize) -> bool {
        let Some(lay) = self.layouts.get(sig) else {
            return false;
        };
        let end = lay.offset + lay.word_len;
        for i in lay.offset..end {
            let fm = self.force_mask[i];
            let eff_xz = (self.xz_words[i] & !fm) | (self.force_xz[i] & fm);
            if eff_xz != 0 {
                return true;
            }
        }
        false
    }

    /// Returns `true` when signal `sig` currently has an active `force` override.
    #[must_use]
    pub fn is_forced(&self, sig: usize) -> bool {
        let Some(lay) = self.layouts.get(sig) else {
            return false;
        };
        self.force_mask[lay.offset..lay.offset + lay.word_len]
            .iter()
            .any(|&w| w != 0)
    }

    /// Number of signals currently under an active `force`.
    #[must_use]
    pub fn forced_signal_count(&self) -> usize {
        (0..self.layouts.len())
            .filter(|&i| self.is_forced(i))
            .count()
    }

    /// Reads the effective (post-`force`) value of signal `sig` into a [`Logic4`].
    #[must_use]
    pub fn read(&self, sig: usize) -> Option<Logic4> {
        let lay = *self.layouts.get(sig)?;
        let end = lay.offset + lay.word_len;
        let mut val = Vec::with_capacity(lay.word_len);
        let mut xz = Vec::with_capacity(lay.word_len);
        for i in lay.offset..end {
            let fm = self.force_mask[i];
            val.push((self.val_words[i] & !fm) | (self.force_val[i] & fm));
            xz.push((self.xz_words[i] & !fm) | (self.force_xz[i] & fm));
        }
        Some(Logic4::from_planes(lay.width, lay.signed, val, xz))
    }

    /// Writes `value` into the underlying driven planes of signal `sig`.
    ///
    /// If `sig` is currently forced, the driven planes still record `value` (so a subsequent
    /// [`Self::release`] restores the latest driven value per IEEE 1800 §10.6.2), while the
    /// returned change flag reflects whether the *effective* observable value changed.
    pub fn write(&mut self, sig: usize, value: &Logic4) -> Option<bool> {
        let lay = *self.layouts.get(sig)?;
        let coerced = Self::coerce_for_layout(lay, value);
        let end = lay.offset + lay.word_len;
        let mut eff_changed = false;
        for (wi, idx) in (lay.offset..end).enumerate() {
            let fm = self.force_mask[idx];
            let old_eff_v = (self.val_words[idx] & !fm) | (self.force_val[idx] & fm);
            let old_eff_x = (self.xz_words[idx] & !fm) | (self.force_xz[idx] & fm);
            self.val_words[idx] = coerced.val[wi];
            self.xz_words[idx] = coerced.xz[wi];
            let new_eff_v = (self.val_words[idx] & !fm) | (self.force_val[idx] & fm);
            let new_eff_x = (self.xz_words[idx] & !fm) | (self.force_xz[idx] & fm);
            if old_eff_v != new_eff_v || old_eff_x != new_eff_x {
                eff_changed = true;
            }
        }
        Some(eff_changed)
    }

    /// Deposits `value` directly onto signal `sig` (overridable by future driver writes).
    pub fn deposit(&mut self, sig: usize, value: &Logic4) -> Option<bool> {
        self.write(sig, value)
    }

    /// Forces signal `sig` to `value`, overriding all normal driver writes until [`Self::release`].
    ///
    /// Returns `Some(true)` if the effective observable value changed.
    pub fn force(&mut self, sig: usize, value: &Logic4) -> Option<bool> {
        let lay = *self.layouts.get(sig)?;
        let coerced = Self::coerce_for_layout(lay, value);
        let end = lay.offset + lay.word_len;
        let last_wi = lay.word_len - 1;
        let top_mask = top_word_mask(lay.width);
        let mut eff_changed = false;
        for (wi, idx) in (lay.offset..end).enumerate() {
            let old_fm = self.force_mask[idx];
            let old_eff_v = (self.val_words[idx] & !old_fm) | (self.force_val[idx] & old_fm);
            let old_eff_x = (self.xz_words[idx] & !old_fm) | (self.force_xz[idx] & old_fm);
            let mask = if wi == last_wi { top_mask } else { u32::MAX };
            self.force_mask[idx] = mask;
            self.force_val[idx] = coerced.val[wi] & mask;
            self.force_xz[idx] = coerced.xz[wi] & mask;
            if old_eff_v != self.force_val[idx] || old_eff_x != self.force_xz[idx] {
                eff_changed = true;
            }
        }
        Some(eff_changed)
    }

    /// Releases any active `force` on signal `sig`, restoring its underlying driven value.
    ///
    /// Returns `Some(true)` if the effective observable value changed.
    pub fn release(&mut self, sig: usize) -> Option<bool> {
        let lay = *self.layouts.get(sig)?;
        let end = lay.offset + lay.word_len;
        let mut eff_changed = false;
        for idx in lay.offset..end {
            let old_fm = self.force_mask[idx];
            if old_fm == 0 {
                continue;
            }
            let old_eff_v = (self.val_words[idx] & !old_fm) | (self.force_val[idx] & old_fm);
            let old_eff_x = (self.xz_words[idx] & !old_fm) | (self.force_xz[idx] & old_fm);
            self.force_mask[idx] = 0;
            self.force_val[idx] = 0;
            self.force_xz[idx] = 0;
            if old_eff_v != self.val_words[idx] || old_eff_x != self.xz_words[idx] {
                eff_changed = true;
            }
        }
        Some(eff_changed)
    }

    fn coerce_for_layout(lay: SignalLayout, value: &Logic4) -> Logic4 {
        let mut coerced = value
            .resize(lay.width, value.is_signed())
            .with_signed(lay.signed);
        if !lay.four_state {
            coerced = coerced.to_two_state();
        }
        coerced
    }
}

/// One staged write produced during partition evaluation for deterministic commit.
#[derive(Clone, Debug, PartialEq, Eq)]
pub struct StagedWrite {
    /// Target signal arena index.
    pub signal: u32,
    /// Producer process arena index (canonical merge tie-breaker).
    pub process: u32,
    /// Monotonic sequence number within the producer process.
    pub seq: u32,
    /// Value to commit.
    pub value: Logic4,
}

/// Cache-line-aligned per-partition write staging log.
///
/// Aligned to 128 bytes to eliminate false sharing across Apple Silicon (M-series)
/// performance cores during parallel partition evaluation.
#[repr(align(128))]
#[derive(Clone, Debug, Default)]
pub struct PartitionWriteLog {
    /// Partition index owning this log.
    pub partition_id: u32,
    /// Staged writes emitted during the current region pass.
    pub writes: Vec<StagedWrite>,
}

impl PartitionWriteLog {
    /// Creates an empty write log for `partition_id`.
    #[must_use]
    pub const fn new(partition_id: u32) -> Self {
        Self {
            partition_id,
            writes: Vec::new(),
        }
    }

    /// Clears staged writes while retaining allocated capacity.
    pub fn clear(&mut self) {
        self.writes.clear();
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn four_state_arithmetic_and_bitwise() {
        let a = Logic4::from_u64(8, false, 0xA5);
        let b = Logic4::from_u64(8, false, 0x0F);
        assert_eq!(a.add(&b).to_u64(), Some(0xB4));
        assert_eq!(a.sub(&b).to_u64(), Some(0x96));
        assert_eq!(a.bit_and(&b).to_u64(), Some(0x05));
        assert_eq!(a.bit_or(&b).to_u64(), Some(0xAF));
        assert_eq!(a.bit_xor(&b).to_u64(), Some(0xAA));

        // 0 & X == 0, 1 | X == 1 (IEEE 1800 Table 11-10/11-11).
        let x = Logic4::all_x(4, false);
        let zero = Logic4::zero(4, false);
        let ones = Logic4::from_u64(4, false, 0xF);
        assert_eq!(zero.bit_and(&x).to_u64(), Some(0));
        assert_eq!(ones.bit_or(&x).to_u64(), Some(0xF));
        assert!(!a.add(&x).is_known());
    }

    #[test]
    fn ieee_edge_table() {
        assert!(Bit4::is_posedge(Bit4::Zero, Bit4::One));
        assert!(Bit4::is_posedge(Bit4::Zero, Bit4::X));
        assert!(Bit4::is_posedge(Bit4::X, Bit4::One));
        assert!(!Bit4::is_posedge(Bit4::One, Bit4::X));
        assert!(Bit4::is_negedge(Bit4::One, Bit4::Zero));
        assert!(Bit4::is_negedge(Bit4::One, Bit4::Z));
        assert!(Bit4::is_negedge(Bit4::Z, Bit4::Zero));
    }

    #[test]
    fn state_buffer_roundtrip_and_alignment() {
        assert_eq!(std::mem::align_of::<PartitionWriteLog>(), 128);
        let specs = vec![
            (1, false, true, Logic4::all_x(1, false)),
            (8, false, false, Logic4::from_u64(8, false, 42)),
        ];
        let mut buf = StateBuffer::from_inits(&specs);
        assert_eq!(buf.read(0).unwrap().bit(0), Bit4::X);
        assert_eq!(buf.read(1).unwrap().to_u64(), Some(42));
        // 2-state signal coerces X to 0.
        assert_eq!(buf.write(1, &Logic4::all_x(8, false)), Some(true));
        assert_eq!(buf.read(1).unwrap().to_u64(), Some(0));
    }
}
