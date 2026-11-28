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

use std::collections::BTreeMap;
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

/// Net resolution kind per IEEE 1800-2023 §6.5 / §28.14.
#[derive(Clone, Copy, Debug, PartialEq, Eq, Hash)]
pub enum NetKind {
    /// Standard `wire` net (undriven bits resolve to `Z`).
    Wire,
    /// Tri-state `tri` net (undriven bits resolve to `Z`).
    Tri,
    /// Resistive pull-down `tri0` net (undriven bits resolve to `0`).
    Tri0,
    /// Resistive pull-up `tri1` net (undriven bits resolve to `1`).
    Tri1,
}

impl NetKind {
    /// Default resolved bit when all drivers are high-impedance (`Z`) or no drivers exist.
    #[inline]
    #[must_use]
    pub const fn undriven_bit(self) -> Bit4 {
        match self {
            Self::Wire | Self::Tri => Bit4::Z,
            Self::Tri0 => Bit4::Zero,
            Self::Tri1 => Bit4::One,
        }
    }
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

    /// Resolves multiple tri-state drivers onto a `width`-bit net per IEEE 1800-2023 Table 6-1 / §28.14.
    ///
    /// For each bit `b` in `0..width.max(1)`:
    /// - Drivers narrower than `width` contribute `Bit4::Z` for bits `>= d.width()`.
    /// - If all drivers drive `Z` (or `drivers` is empty), the bit resolves to `net_kind.undriven_bit()`.
    /// - If all active (non-`Z`) drivers agree on `0` or `1`, the bit resolves to that value.
    /// - Contention (`0` vs `1`) or any active `X` driver resolves to `Bit4::X`.
    #[must_use]
    pub fn resolve_tri<'a, I>(width: u32, drivers: I, net_kind: NetKind) -> Self
    where
        I: IntoIterator<Item = &'a Self>,
    {
        Self::resolve_tri_per_bit(width, drivers, net_kind, None)
    }

    /// Resolves multiple tri-state drivers onto a `width`-bit net per IEEE 1800-2023 Table 6-1 / §28.14,
    /// using optional per-bit [`NetKind`] overrides (`per_bit[bit_idx]`) for undriven bits.
    ///
    /// Bits where `per_bit` is `None` or shorter than `width` fall back to `default_net_kind`.
    #[must_use]
    pub fn resolve_tri_per_bit<'a, I>(
        width: u32,
        drivers: I,
        default_net_kind: NetKind,
        per_bit: Option<&[NetKind]>,
    ) -> Self
    where
        I: IntoIterator<Item = &'a Self>,
    {
        let w = width.max(1);
        let n = word_count(w);
        let mut seen_0 = vec![0u32; n];
        let mut seen_1 = vec![0u32; n];
        let mut seen_x = vec![0u32; n];

        for d in drivers {
            if d.width == 0 {
                continue;
            }
            let d_words = d.val.len().min(n);
            for wi in 0..d_words {
                let valid_mask = if wi + 1 == d.val.len() && d.width < w {
                    top_word_mask(d.width)
                } else {
                    u32::MAX
                };
                let v = d.val[wi];
                let x = d.xz[wi];
                seen_0[wi] |= (!v & !x) & valid_mask;
                seen_1[wi] |= (v & !x) & valid_mask;
                seen_x[wi] |= (!v & x) & valid_mask;
            }
        }

        let (default_v, default_x) = default_net_kind.undriven_bit().to_planes();
        let default_val_word = if default_v { u32::MAX } else { 0 };
        let default_xz_word = if default_x { u32::MAX } else { 0 };

        let mut out = Self::zero(w, false);
        for i in 0..n {
            let (undriv_val_word, undriv_xz_word) = match per_bit {
                None => (default_val_word, default_xz_word),
                Some(kinds) => {
                    let mut uv = 0u32;
                    let mut ux = 0u32;
                    let base_bit = i * 32;
                    for bit in 0..32usize {
                        let abs_bit = base_bit + bit;
                        if abs_bit >= w as usize {
                            break;
                        }
                        let nk = kinds.get(abs_bit).copied().unwrap_or(default_net_kind);
                        let (bv, bx) = nk.undriven_bit().to_planes();
                        if bv {
                            uv |= 1u32 << bit;
                        }
                        if bx {
                            ux |= 1u32 << bit;
                        }
                    }
                    (uv, ux)
                }
            };
            let s0 = seen_0[i];
            let s1 = seen_1[i];
            let sx = seen_x[i];
            let all_z = !(s0 | s1 | sx);
            let only_1 = s1 & !s0 & !sx;
            let only_0 = s0 & !s1 & !sx;
            let is_x = !(all_z | only_0 | only_1);
            out.val[i] = only_1 | (all_z & undriv_val_word);
            out.xz[i] = is_x | (all_z & undriv_xz_word);
        }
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

    /// Compact VCD bit-vector string (without leading `b` or trailing identifier),
    /// preserving the IEEE 1364-2005 §18.2.1 Table 18-1 left-extension bit.
    #[must_use]
    pub fn to_vcd_bits(&self) -> String {
        if self.width == 1 {
            return self.bit(0).to_char().to_string();
        }
        let full = self.format_bin();
        let bytes = full.as_bytes();
        if bytes.is_empty() {
            return full;
        }
        let first = bytes[0];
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

    /// Formats the vector compactly (`N'b...` for width <= 8, `N'h...` for wider vectors).
    #[must_use]
    pub fn format_compact(&self) -> String {
        if self.width <= 8 {
            self.to_string()
        } else {
            format!("{}'h{}", self.width, self.format_hex())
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

impl SignalLayout {
    /// Returns the contiguous `val_words` / `xz_words` index range occupied by this signal.
    #[inline]
    #[must_use]
    pub const fn word_range(self) -> std::ops::Range<usize> {
        self.offset..self.offset + self.word_len
    }

    /// Returns the bitmask of valid bits in the highest `u32` word of this signal.
    #[inline]
    #[must_use]
    pub const fn top_mask(self) -> u32 {
        top_word_mask(self.width)
    }
}

/// Memory layout descriptor for one fixed-size unpacked array inside a [`StateBuffer`].
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct ArrayLayout {
    /// Word offset into `StateBuffer::array_val_words` and `StateBuffer::array_xz_words`.
    pub offset: usize,
    /// Total number of elements in the array.
    pub elem_count: usize,
    /// Element packed bit width (`>= 1`).
    pub elem_width: u32,
    /// Number of 32-bit words per element (`word_count(elem_width)`).
    pub words_per_elem: usize,
    /// Four-state (`logic`/`reg`) vs two-state (`bit`/`int`).
    pub four_state: bool,
}

/// Flat Structure-of-Arrays (SoA) four-state signal and array arena with orthogonal `force` planes.
///
/// All signal and unpacked-array values live in contiguous `u32` arrays (`val_words`,
/// `xz_words`, `array_val_words`, `array_xz_words`, plus `force_mask`, `force_val`,
/// `force_xz`), enabling zero-pointer-chasing CPU evaluation, direct zero-copy mapping
/// onto GPU storage buffers (e.g., Apple Silicon `MTLStorageModeShared` / `wgpu`), and
/// future zero-copy `svrun-sc` C++17 bindings.
#[derive(Clone, Debug, Default, PartialEq, Eq)]
pub struct StateBuffer {
    layouts: Vec<SignalLayout>,
    val_words: Vec<u32>,
    xz_words: Vec<u32>,
    force_mask: Vec<u32>,
    force_val: Vec<u32>,
    force_xz: Vec<u32>,
    array_layouts: Vec<ArrayLayout>,
    array_val_words: Vec<u32>,
    array_xz_words: Vec<u32>,
}

impl StateBuffer {
    /// Allocates a new [`StateBuffer`] initialized with the given signal specs
    /// `(width, signed, four_state, initial_value)`.
    #[must_use]
    pub fn from_inits(specs: &[(u32, bool, bool, Logic4)]) -> Self {
        Self::from_inits_and_arrays(specs, &[])
    }

    /// Allocates a new [`StateBuffer`] initialized with signal specs
    /// `(width, signed, four_state, initial_value)` and fixed-size unpacked array specs
    /// `(elem_count, elem_width, four_state)`.
    ///
    /// Per IEEE 1800-2023 §6.8 / §7.4, four-state unpacked arrays start filled with `X`
    /// and two-state unpacked arrays start filled with `0`.
    #[must_use]
    pub fn from_inits_and_arrays(
        specs: &[(u32, bool, bool, Logic4)],
        arrays: &[(usize, u32, bool)],
    ) -> Self {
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

        let mut array_layouts = Vec::with_capacity(arrays.len());
        let mut total_arr_words = 0usize;
        for &(elem_count, elem_width, four_state) in arrays {
            let ew = elem_width.max(1);
            let words_per_elem = word_count(ew);
            let elem_words = elem_count.saturating_mul(words_per_elem);
            array_layouts.push(ArrayLayout {
                offset: total_arr_words,
                elem_count,
                elem_width: ew,
                words_per_elem,
                four_state,
            });
            total_arr_words += elem_words;
        }

        let array_val_words = vec![0; total_arr_words];
        let mut array_xz_words = vec![0; total_arr_words];
        for lay in &array_layouts {
            if !lay.four_state || lay.elem_count == 0 {
                continue;
            }
            let top_mask = top_word_mask(lay.elem_width);
            let last_wi = lay.words_per_elem - 1;
            for elem in 0..lay.elem_count {
                let base = lay.offset + elem * lay.words_per_elem;
                for wi in 0..lay.words_per_elem {
                    array_xz_words[base + wi] = if wi == last_wi { top_mask } else { u32::MAX };
                }
            }
        }

        let mut buf = Self {
            layouts,
            val_words: vec![0; total_words],
            xz_words: vec![0; total_words],
            force_mask: vec![0; total_words],
            force_val: vec![0; total_words],
            force_xz: vec![0; total_words],
            array_layouts,
            array_val_words,
            array_xz_words,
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

    /// Contiguous planar force-value word slice (paired with [`Self::force_mask_words`]).
    #[inline]
    #[must_use]
    pub fn force_val_words(&self) -> &[u32] {
        &self.force_val
    }

    /// Contiguous planar force-unknown-mask word slice (paired with [`Self::force_mask_words`]).
    #[inline]
    #[must_use]
    pub fn force_xz_words(&self) -> &[u32] {
        &self.force_xz
    }

    /// Returns the effective `(val, xz)` word pair at flat `word_idx`, blending any active `force` mask.
    ///
    /// Computes `((val & !fm) | (force_val & fm), (xz & !fm) | (force_xz & fm))`, or `None` if
    /// `word_idx` is out of bounds.
    #[inline]
    #[must_use]
    pub fn effective_word(&self, word_idx: usize) -> Option<(u32, u32)> {
        let vw = *self.val_words.get(word_idx)?;
        let xw = *self.xz_words.get(word_idx)?;
        let fm = *self.force_mask.get(word_idx)?;
        let fv = *self.force_val.get(word_idx)?;
        let fx = *self.force_xz.get(word_idx)?;
        Some(((vw & !fm) | (fv & fm), (xw & !fm) | (fx & fm)))
    }

    /// Copies the effective (post-`force`) planar `(val, xz)` words of signal `sig` into
    /// `out_val` and `out_xz`, returning `Some(word_len)` on success.
    ///
    /// Uses a fast slice copy when unforced and blends per-word when `force_mask` is non-zero.
    /// Returns `None` if `sig` is out of bounds or either output slice is shorter than `word_len`.
    pub fn read_effective_words(
        &self,
        sig: usize,
        out_val: &mut [u32],
        out_xz: &mut [u32],
    ) -> Option<usize> {
        let lay = *self.layouts.get(sig)?;
        if out_val.len() < lay.word_len || out_xz.len() < lay.word_len {
            return None;
        }
        let range = lay.word_range();
        if self.force_mask[range.clone()].iter().all(|&w| w == 0) {
            out_val[..lay.word_len].copy_from_slice(&self.val_words[range.clone()]);
            out_xz[..lay.word_len].copy_from_slice(&self.xz_words[range]);
        } else {
            for (wi, idx) in range.enumerate() {
                let fm = self.force_mask[idx];
                out_val[wi] = (self.val_words[idx] & !fm) | (self.force_val[idx] & fm);
                out_xz[wi] = (self.xz_words[idx] & !fm) | (self.force_xz[idx] & fm);
            }
        }
        Some(lay.word_len)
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

    /// Reads the underlying driven (pre-`force`) value of signal `sig` into a [`Logic4`].
    ///
    /// Used by partial-slice read-modify-write paths so unforced bits keep their driven values
    /// when a `force` is active and later released.
    #[must_use]
    pub fn read_driven(&self, sig: usize) -> Option<Logic4> {
        let lay = *self.layouts.get(sig)?;
        let end = lay.offset + lay.word_len;
        let val = self.val_words[lay.offset..end].to_vec();
        let xz = self.xz_words[lay.offset..end].to_vec();
        Some(Logic4::from_planes(lay.width, lay.signed, val, xz))
    }

    /// Blends a provisional `driven` value with any active `force` override on signal `sig`.
    ///
    /// Used by intra-block and intra-function read-after-write overlays so reading a forced
    /// signal after writing to it still observes active `force` bits per IEEE 1800-2023 §10.6.2,
    /// while keeping the underlying driven overlay intact for later slice writes and `release`.
    #[must_use]
    pub fn blend_forced(&self, sig: usize, driven: &Logic4) -> Option<Logic4> {
        let lay = *self.layouts.get(sig)?;
        let coerced = Self::coerce_for_layout(lay, driven);
        let end = lay.offset + lay.word_len;
        if self.force_mask[lay.offset..end].iter().all(|&w| w == 0) {
            return Some(coerced);
        }
        let mut val = Vec::with_capacity(lay.word_len);
        let mut xz = Vec::with_capacity(lay.word_len);
        for (wi, idx) in (lay.offset..end).enumerate() {
            let fm = self.force_mask[idx];
            val.push((coerced.val[wi] & !fm) | (self.force_val[idx] & fm));
            xz.push((coerced.xz[wi] & !fm) | (self.force_xz[idx] & fm));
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

    /// Number of unpacked arrays stored in this buffer.
    #[inline]
    #[must_use]
    pub fn array_count(&self) -> usize {
        self.array_layouts.len()
    }

    /// Layout metadata for unpacked array `array_id`.
    #[inline]
    #[must_use]
    pub fn array_layout(&self, array_id: u32) -> Option<ArrayLayout> {
        self.array_layouts.get(array_id as usize).copied()
    }

    /// Number of elements in unpacked array `array_id` (`0` if invalid).
    #[inline]
    #[must_use]
    pub fn array_len(&self, array_id: u32) -> usize {
        self.array_layouts
            .get(array_id as usize)
            .map_or(0, |l| l.elem_count)
    }

    /// Packed element bit width of unpacked array `array_id` (`0` if invalid).
    #[inline]
    #[must_use]
    pub fn array_elem_width(&self, array_id: u32) -> u32 {
        self.array_layouts
            .get(array_id as usize)
            .map_or(0, |l| l.elem_width)
    }

    /// Contiguous planar value-word slice for unpacked arrays (for SIMD or GPU buffer upload).
    #[inline]
    #[must_use]
    pub fn array_val_words(&self) -> &[u32] {
        &self.array_val_words
    }

    /// Contiguous planar unknown-mask word slice for unpacked arrays (for SIMD or GPU buffer upload).
    #[inline]
    #[must_use]
    pub fn array_xz_words(&self) -> &[u32] {
        &self.array_xz_words
    }

    /// Reads one flattened element from unpacked array `array_id`, returning `None` if out of bounds.
    #[must_use]
    pub fn read_array_elem(&self, array_id: u32, flat_idx: usize) -> Option<Logic4> {
        let lay = *self.array_layouts.get(array_id as usize)?;
        if flat_idx >= lay.elem_count {
            return None;
        }
        let base = lay.offset + flat_idx * lay.words_per_elem;
        let end = base + lay.words_per_elem;
        Some(Logic4::from_planes(
            lay.elem_width,
            false,
            self.array_val_words[base..end].to_vec(),
            self.array_xz_words[base..end].to_vec(),
        ))
    }

    /// Writes `val` into one flattened element of unpacked array `array_id`.
    ///
    /// Out-of-bounds `array_id` or `flat_idx` is ignored and returns `false` per IEEE 1800-2023 §7.4.6.
    /// Returns `true` when any word of the target element changed.
    pub fn write_array_elem(&mut self, array_id: u32, flat_idx: usize, val: &Logic4) -> bool {
        let Some(lay) = self.array_layouts.get(array_id as usize).copied() else {
            return false;
        };
        if flat_idx >= lay.elem_count {
            return false;
        }
        let mut coerced = val
            .resize(lay.elem_width, val.is_signed())
            .with_signed(false);
        if !lay.four_state {
            coerced = coerced.to_two_state();
        }
        let base = lay.offset + flat_idx * lay.words_per_elem;
        let mut changed = false;
        for wi in 0..lay.words_per_elem {
            let idx = base + wi;
            if self.array_val_words[idx] != coerced.val[wi]
                || self.array_xz_words[idx] != coerced.xz[wi]
            {
                changed = true;
            }
            self.array_val_words[idx] = coerced.val[wi];
            self.array_xz_words[idx] = coerced.xz[wi];
        }
        changed
    }
}

/// One staged write produced during partition evaluation for deterministic commit.
#[derive(Clone, Debug, PartialEq, Eq)]
pub struct StagedWrite {
    /// Target signal arena index.
    pub signal: u32,
    /// Optional `(lo, width)` bit-slice for partial non-net writes (`None` = full signal).
    pub slice: Option<(u32, u32)>,
    /// Producer process arena index (canonical merge tie-breaker).
    pub process: u32,
    /// Monotonic sequence number within the producer process.
    pub seq: u32,
    /// Value to commit (slice-sized when `slice` is `Some`, full-width when `None`).
    pub value: Logic4,
}

/// One staged unpacked-array element write produced during partition evaluation.
#[derive(Clone, Debug, PartialEq, Eq)]
pub struct StagedArrayWrite {
    /// Target array arena index.
    pub array: u32,
    /// Flattened zero-based element index.
    pub elem_idx: u32,
    /// Optional `(lo, width)` packed bit-slice (`None` = full element).
    pub slice: Option<(u32, u32)>,
    /// Producer process arena index (canonical merge tie-breaker).
    pub process: u32,
    /// Monotonic sequence number within the producer process.
    pub seq: u32,
    /// Value to commit (slice-sized when `slice` is `Some`, full-element when `None`).
    pub value: Logic4,
}

/// Compact source location stored in [`PartitionWriteLog`] without importing `crate::ir`.
#[derive(Clone, Copy, Debug, Default, PartialEq, Eq, Hash)]
pub struct StagedLoc {
    /// 1-based file index (`0` = unknown).
    pub file: u32,
    /// 1-based line number (`0` = unknown).
    pub line: u32,
    /// 1-based byte column (`0` = unknown).
    pub column: u32,
    /// Outermost macro expansion site `(file, line)` if expanded from a macro.
    pub expansion: Option<(u32, u32)>,
}

/// Compact conditional branch decision captured in [`PartitionWriteLog`].
#[derive(Clone, Debug, PartialEq, Eq)]
pub struct StagedBranch {
    /// Source location of the branch condition or case arm.
    pub loc: StagedLoc,
    /// Branch kind code (`0 = If`, `1 = Case`, `2 = Ternary`).
    pub kind: u8,
    /// Compact branch condition or arm pattern text.
    pub condition: String,
    /// Compact evaluated value string of the branch condition/discriminant.
    pub evaluated: String,
    /// Whether this branch arm was taken.
    pub taken: bool,
}

/// Provenance metadata aligned 1:1 with [`PartitionWriteLog::writes`] when attribution is enabled.
#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
pub struct StagedWriteAttr {
    /// Optional statement ID (`StmtId::0`) that produced this write.
    pub stmt_id: Option<u32>,
    /// Optional source location of the statement that produced this write.
    pub loc: Option<StagedLoc>,
    /// Start index into [`PartitionWriteLog::branches`].
    pub branch_start: u32,
    /// Number of entries in [`PartitionWriteLog::branches`] belonging to this write.
    pub branch_len: u32,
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
    /// Staged signal writes emitted during the current region pass.
    pub writes: Vec<StagedWrite>,
    /// Staged unpacked-array element writes emitted during the current region pass.
    pub array_writes: Vec<StagedArrayWrite>,
    /// Optional per-write provenance aligned 1:1 with [`Self::writes`] when attribution is enabled.
    pub write_attrs: Vec<StagedWriteAttr>,
    /// Flattened branch decision table indexed by [`StagedWriteAttr`].
    pub branches: Vec<StagedBranch>,
}

impl PartitionWriteLog {
    /// Creates an empty write log for `partition_id`.
    #[must_use]
    pub const fn new(partition_id: u32) -> Self {
        Self {
            partition_id,
            writes: Vec::new(),
            array_writes: Vec::new(),
            write_attrs: Vec::new(),
            branches: Vec::new(),
        }
    }

    /// Clears staged signal and array writes while retaining allocated capacity.
    pub fn clear(&mut self) {
        self.writes.clear();
        self.array_writes.clear();
        self.write_attrs.clear();
        self.branches.clear();
    }

    /// Returns `true` if no signal or array writes are currently staged.
    #[inline]
    #[must_use]
    pub fn is_empty(&self) -> bool {
        self.writes.is_empty() && self.array_writes.is_empty()
    }
}

/// Deterministic ordered key for IEEE 1800-2023 §7.8 associative arrays (`T aa[K]`).
#[derive(Clone, Debug, PartialEq, Eq, PartialOrd, Ord, Hash)]
pub enum AssocKey {
    /// Integral key fitting in signed 128 bits (`int`, `integer`, `bit [N:0]`, `logic [N:0]`).
    Int(i128),
    /// String key (`T aa[string]`).
    Str(String),
    /// Arbitrary-width integral key (>128 bits) stored MSB-word-first for lexicographical ordering.
    Bits(Vec<u32>),
}

impl AssocKey {
    /// Converts a [`SimValue`] into an [`AssocKey`], coercing to `string` when `key_is_string` is `true`.
    #[must_use]
    pub fn from_sim_value(val: &SimValue, key_is_string: bool) -> Option<Self> {
        if key_is_string {
            return Some(Self::Str(val.to_sv_string()));
        }
        match val {
            SimValue::Str(s) => Some(Self::Str(s.clone())),
            SimValue::Logic(l) => {
                if !l.is_known() {
                    return None;
                }
                if l.width() <= 128 {
                    l.to_i128().map(Self::Int)
                } else {
                    let mut words = l.val_words().to_vec();
                    words.reverse();
                    Some(Self::Bits(words))
                }
            }
            SimValue::Handle(h) | SimValue::Vif(h) | SimValue::Event(h) => {
                Some(Self::Int(i128::from(h.unwrap_or(0))))
            }
            SimValue::Real(bits) => Some(Self::Int(i128::from(*bits))),
            SimValue::Chandle(ptr) => Some(Self::Int(i128::from(*ptr))),
            SimValue::Seq(_) | SimValue::Assoc(_) => None,
        }
    }

    /// Converts this key back into a [`SimValue`] matching the declared key shape.
    #[must_use]
    pub fn to_sim_value(&self, width: u32, signed: bool) -> SimValue {
        match self {
            Self::Str(s) => SimValue::Str(s.clone()),
            Self::Int(n) => {
                let w = width.max(1);
                if signed {
                    let mut l = Logic4::from_u128(w, true, *n as u128);
                    if w > 128 && *n < 0 {
                        let mut vw = l.val_words().to_vec();
                        for word in vw.iter_mut().skip(4) {
                            *word = u32::MAX;
                        }
                        l = Logic4::from_planes(w, true, vw, vec![0; word_count(w)]);
                    }
                    SimValue::Logic(l)
                } else {
                    SimValue::Logic(Logic4::from_u128(w, false, *n as u128))
                }
            }
            Self::Bits(msb_words) => {
                let mut lsb = msb_words.clone();
                lsb.reverse();
                let w = width.max((lsb.len() as u32).saturating_mul(32)).max(1);
                SimValue::Logic(Logic4::from_planes(w, signed, lsb, vec![0; word_count(w)]))
            }
        }
    }
}

/// Unified runtime value for IEEE 1800-2023 RTL packed vectors and dynamic HVL objects.
///
/// RTL signals and fixed unpacked arrays remain in the flat planar [`StateBuffer`] arenas;
/// [`SimValue`] is used by behavioral HVL expressions, `string`s, dynamic containers,
/// `virtual interface` handles, named `event`s, `semaphore`s, `mailbox`es, and `class` objects.
#[derive(Clone, Debug, PartialEq, Eq)]
pub enum SimValue {
    /// Four-state packed bit-vector (`logic`, `bit`, `int`, `byte`, packed struct, enum).
    Logic(Logic4),
    /// Dynamic IEEE 1800-2023 §6.16 `string`.
    Str(String),
    /// Heap-allocated dynamic handle (class object, `semaphore`, `mailbox`; `None` is `null`).
    Handle(Option<u32>),
    /// Virtual interface handle (`None` is `null`, `Some(scope_id)` is an elaborated interface scope).
    Vif(Option<u32>),
    /// Named `event` handle (`None` is `null`, `Some(event_id)` indexes the kernel event table).
    Event(Option<u32>),
    /// Dynamic queue (`T q[$]`, §7.10) or dynamic array (`T arr[]`, §7.5).
    Seq(Vec<SimValue>),
    /// Associative array (`T aa[K]`, §7.8) with deterministic sorted key iteration.
    Assoc(BTreeMap<AssocKey, SimValue>),
    /// IEEE 754 `real` (`double`) stored as raw `f64::to_bits()` for deterministic `Eq` semantics.
    Real(u64),
    /// Opaque IEEE 1800-2023 §6.14 `chandle` pointer token (`0` represents `null`).
    Chandle(u64),
}

impl SimValue {
    /// Constructs a [`SimValue::Real`] from an `f64`.
    #[must_use]
    pub const fn from_f64(value: f64) -> Self {
        Self::Real(value.to_bits())
    }

    /// Converts `self` to an `f64` per IEEE 1800-2023 real-conversion rules.
    #[must_use]
    #[allow(clippy::cast_precision_loss)]
    pub fn as_f64(&self) -> f64 {
        match self {
            Self::Real(bits) => f64::from_bits(*bits),
            Self::Logic(l) => l.to_i128().map_or(0.0, |v| v as f64),
            Self::Chandle(p) => *p as f64,
            Self::Str(s) => s.trim().parse::<f64>().unwrap_or(0.0),
            Self::Handle(h) | Self::Vif(h) | Self::Event(h) => f64::from(u8::from(h.is_some())),
            Self::Seq(v) => v.len() as f64,
            Self::Assoc(m) => m.len() as f64,
        }
    }

    /// Converts a packed [`Logic4`] to a SystemVerilog string by unpacking non-zero ASCII bytes
    /// MSB-first per IEEE 1800-2023 §6.16 and §21.2.1.6.
    #[must_use]
    pub fn logic_to_sv_string(val: &Logic4) -> String {
        let num_bytes = val.width().div_ceil(8);
        let mut bytes = Vec::with_capacity(num_bytes as usize);
        for b in (0..num_bytes).rev() {
            let mut ch = 0u8;
            for bit in 0..8u32 {
                let idx = b * 8 + bit;
                if idx < val.width() && val.bit(idx) == Bit4::One {
                    ch |= 1u8 << bit;
                }
            }
            if ch != 0 {
                bytes.push(ch);
            }
        }
        String::from_utf8_lossy(&bytes).into_owned()
    }

    /// Packs a SystemVerilog `string` into an unsigned 2-state [`Logic4`] (8 bits per byte, MSB first).
    #[must_use]
    pub fn sv_string_to_logic(s: &str) -> Logic4 {
        let bytes = s.as_bytes();
        if bytes.is_empty() {
            return Logic4::zero(8, false);
        }
        let width = (bytes.len() as u32).saturating_mul(8).max(8);
        let mut out = Logic4::zero(width, false);
        for (i, &byte) in bytes.iter().enumerate() {
            let byte_lsb = ((bytes.len() - 1 - i) as u32) * 8;
            for bit in 0..8u32 {
                if (byte >> bit) & 1 != 0 {
                    out.set_bit(byte_lsb + bit, Bit4::One);
                }
            }
        }
        out
    }

    /// Converts `self` to a [`Logic4`] value (coercing strings and handles cleanly when needed).
    #[must_use]
    pub fn to_logic(&self) -> Logic4 {
        match self {
            Self::Logic(l) => l.clone(),
            Self::Str(s) => Self::sv_string_to_logic(s),
            Self::Handle(h) | Self::Vif(h) | Self::Event(h) => Logic4::from_bool(h.is_some()),
            Self::Seq(v) => Logic4::from_u64(32, true, v.len() as u64),
            Self::Assoc(m) => Logic4::from_u64(32, true, m.len() as u64),
            Self::Real(bits) => {
                let v = f64::from_bits(*bits).round();
                let n = if v.is_finite() { v as i64 } else { 0 };
                Logic4::from_i64(64, true, n)
            }
            Self::Chandle(ptr) => Logic4::from_u64(64, false, *ptr),
        }
    }

    /// Converts `self` to a SystemVerilog string representation (for `%s` and string coercion).
    #[must_use]
    pub fn to_sv_string(&self) -> String {
        match self {
            Self::Str(s) => s.clone(),
            Self::Logic(l) => Self::logic_to_sv_string(l),
            Self::Handle(None) | Self::Vif(None) | Self::Event(None) | Self::Chandle(0) => {
                "null".to_string()
            }
            Self::Handle(Some(id)) => format!("obj@{id}"),
            Self::Vif(Some(id)) => format!("vif@{id}"),
            Self::Event(Some(id)) => format!("event@{id}"),
            Self::Real(bits) => format!("{}", f64::from_bits(*bits)),
            Self::Chandle(ptr) => format!("0x{ptr:x}"),
            Self::Seq(v) => {
                let parts: Vec<String> = v.iter().map(Self::format_pattern_elem).collect();
                format!("'{{{}}}", parts.join(", "))
            }
            Self::Assoc(m) => {
                let parts: Vec<String> = m
                    .iter()
                    .map(|(k, v)| match k {
                        AssocKey::Str(s) => format!("\"{s}\":{}", v.format_pattern_elem()),
                        AssocKey::Int(n) => format!("{n}:{}", v.format_pattern_elem()),
                        AssocKey::Bits(w) => format!("{w:?}:{}", v.format_pattern_elem()),
                    })
                    .collect();
                format!("'{{{}}}", parts.join(", "))
            }
        }
    }

    /// Formats one element for `%p` assignment-pattern display.
    #[must_use]
    pub fn format_pattern_elem(&self) -> String {
        match self {
            Self::Logic(l) => l.format_dec(),
            Self::Str(s) => format!("\"{s}\""),
            _ => self.to_sv_string(),
        }
    }

    /// Evaluates IEEE 1800-2023 §12.4 truthiness on `self`.
    #[must_use]
    pub fn is_truthy(&self) -> bool {
        match self {
            Self::Logic(l) => l.is_truthy(),
            Self::Str(s) => !s.is_empty(),
            Self::Handle(h) | Self::Vif(h) | Self::Event(h) => h.is_some(),
            Self::Real(bits) => {
                let v = f64::from_bits(*bits);
                v != 0.0 && !v.is_nan()
            }
            Self::Chandle(ptr) => *ptr != 0,
            Self::Seq(v) => !v.is_empty(),
            Self::Assoc(m) => !m.is_empty(),
        }
    }

    /// Returns `true` if `self` is a `null` handle, `null` virtual interface, `null` event, or `null` chandle.
    #[must_use]
    pub const fn is_null(&self) -> bool {
        matches!(
            self,
            Self::Handle(None) | Self::Vif(None) | Self::Event(None) | Self::Chandle(0)
        )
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
        assert!(std::mem::size_of::<PartitionWriteLog>() <= 128);
        assert_eq!(
            Logic4::from_u64(4, false, 0b1010).format_compact(),
            "4'b1010"
        );
        assert_eq!(
            Logic4::from_u64(12, false, 0xABC).format_compact(),
            "12'habc"
        );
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

    #[test]
    fn net_kind_and_resolve_tri_table() {
        assert_eq!(NetKind::Wire.undriven_bit(), Bit4::Z);
        assert_eq!(NetKind::Tri.undriven_bit(), Bit4::Z);
        assert_eq!(NetKind::Tri0.undriven_bit(), Bit4::Zero);
        assert_eq!(NetKind::Tri1.undriven_bit(), Bit4::One);

        // Empty drivers fall back to net_kind.
        let empty: [&Logic4; 0] = [];
        assert_eq!(
            Logic4::resolve_tri(4, empty, NetKind::Wire),
            Logic4::all_z(4, false)
        );
        assert_eq!(
            Logic4::resolve_tri(4, empty, NetKind::Tri0),
            Logic4::zero(4, false)
        );
        assert_eq!(
            Logic4::resolve_tri(4, empty, NetKind::Tri1),
            Logic4::filled(4, false, Bit4::One)
        );

        // Per-bit resolution: bit0: 0+z=0, bit1: 1+z=1, bit2: 0+1=x, bit3: x+z=x, bit4: z+z=1(tri1).
        let d0 = Logic4::parse_sv_literal("5'bzz010").unwrap();
        let d1 = Logic4::parse_sv_literal("5'bzx1zz").unwrap();
        let res = Logic4::resolve_tri(5, [&d0, &d1], NetKind::Tri1);
        assert_eq!(res.bit(0), Bit4::Zero);
        assert_eq!(res.bit(1), Bit4::One);
        assert_eq!(res.bit(2), Bit4::X);
        assert_eq!(res.bit(3), Bit4::X);
        assert_eq!(res.bit(4), Bit4::One);

        // Narrower driver (5-bit) on a 40-bit (>32-bit, non-aligned) net must treat bits >= 5 as Z, not 0.
        let narrow = Logic4::parse_sv_literal("5'b10101").unwrap();
        let wide_pull = Logic4::filled(40, false, Bit4::Z);
        let res_wide = Logic4::resolve_tri(40, [&narrow, &wide_pull], NetKind::Tri1);
        assert_eq!(res_wide.slice(0, 5), narrow);
        for b in 5..40 {
            assert_eq!(res_wide.bit(b), Bit4::One);
        }
        // Unused top bits in word 1 (>= 40) must remain masked to 0.
        assert_eq!(res_wide.val_words()[1] >> 8, 0);
        assert_eq!(res_wide.xz_words()[1] >> 8, 0);
    }

    #[test]
    fn resolve_tri_per_bit_heterogeneous_and_override() {
        let per_bit = [NetKind::Tri1, NetKind::Wire, NetKind::Wire, NetKind::Tri0];
        let empty: [&Logic4; 0] = [];
        let idle = Logic4::resolve_tri_per_bit(4, empty, NetKind::Wire, Some(&per_bit));
        assert_eq!(idle, Logic4::parse_sv_literal("4'b0zz1").unwrap());

        // Strong 0 overrides pullup bit 0, strong 1 overrides pulldown bit 3, Z leaves pulls intact.
        let drv = Logic4::parse_sv_literal("4'b1zz0").unwrap();
        let overridden = Logic4::resolve_tri_per_bit(4, [&drv], NetKind::Wire, Some(&per_bit));
        assert_eq!(overridden, Logic4::parse_sv_literal("4'b1zz0").unwrap());

        // Wide (>32-bit) per-bit slice shorter than width falls back to default_net_kind.
        let mut wide_kinds = vec![NetKind::Wire; 35];
        wide_kinds[0] = NetKind::Tri1;
        wide_kinds[33] = NetKind::Tri0;
        let wide_idle = Logic4::resolve_tri_per_bit(40, empty, NetKind::Wire, Some(&wide_kinds));
        assert_eq!(wide_idle.bit(0), Bit4::One);
        assert_eq!(wide_idle.bit(33), Bit4::Zero);
        assert_eq!(wide_idle.bit(39), Bit4::Z);
    }

    #[test]
    fn state_buffer_planar_arrays_and_write_log() {
        let sig_specs = vec![(4, false, true, Logic4::zero(4, false))];
        let arr_specs = vec![
            (4, 12, true),  // 4 elements x 12-bit 4-state
            (3, 40, false), // 3 elements x 40-bit 2-state
        ];
        let mut buf = StateBuffer::from_inits_and_arrays(&sig_specs, &arr_specs);
        assert_eq!(buf.array_count(), 2);
        assert_eq!(buf.array_len(0), 4);
        assert_eq!(buf.array_elem_width(0), 12);
        assert_eq!(buf.array_len(1), 3);
        assert_eq!(buf.array_elem_width(1), 40);
        assert_eq!(buf.array_len(99), 0);

        // 4-state array initialized to 'x; 2-state array initialized to '0.
        assert_eq!(buf.read_array_elem(0, 2), Some(Logic4::all_x(12, false)));
        assert_eq!(buf.read_array_elem(1, 1), Some(Logic4::zero(40, false)));
        assert_eq!(buf.read_array_elem(0, 4), None);

        // Writes, change detection, 2-state coercion, and ignored OOB writes.
        let v12 = Logic4::from_u64(12, false, 0xABC);
        assert!(buf.write_array_elem(0, 2, &v12));
        assert!(!buf.write_array_elem(0, 2, &v12));
        assert_eq!(buf.read_array_elem(0, 2), Some(v12));
        assert!(!buf.write_array_elem(0, 99, &Logic4::from_u64(12, false, 1)));
        assert!(!buf.write_array_elem(99, 0, &Logic4::from_u64(12, false, 1)));

        // 2-state array coerces X/Z to 0 on write.
        assert!(buf.write_array_elem(1, 0, &Logic4::from_u64(40, false, 0x1_0000_0005)));
        assert_eq!(
            buf.read_array_elem(1, 0).unwrap().to_u64(),
            Some(0x1_0000_0005)
        );
        assert!(buf.write_array_elem(1, 0, &Logic4::all_x(40, false)));
        assert_eq!(buf.read_array_elem(1, 0), Some(Logic4::zero(40, false)));
        assert_eq!(buf.array_val_words().len(), 10);
        assert_eq!(buf.array_xz_words().len(), 10);

        // PartitionWriteLog alignment & array_writes clearing.
        let mut log = PartitionWriteLog::new(3);
        assert!(log.is_empty());
        log.writes.push(StagedWrite {
            signal: 0,
            slice: None,
            process: 1,
            seq: 0,
            value: Logic4::from_bool(true),
        });
        log.array_writes.push(StagedArrayWrite {
            array: 0,
            elem_idx: 2,
            slice: None,
            process: 1,
            seq: 1,
            value: Logic4::from_u64(12, false, 7),
        });
        log.branches.push(StagedBranch {
            loc: StagedLoc {
                file: 1,
                line: 10,
                column: 5,
                expansion: None,
            },
            kind: 0,
            condition: "en".to_string(),
            evaluated: "1'b1".to_string(),
            taken: true,
        });
        log.write_attrs.push(StagedWriteAttr {
            stmt_id: Some(0),
            loc: Some(StagedLoc {
                file: 1,
                line: 11,
                column: 9,
                expansion: None,
            }),
            branch_start: 0,
            branch_len: 1,
        });
        assert!(!log.is_empty());
        log.clear();
        assert!(log.is_empty());
        assert_eq!(log.write_attrs.len(), 0);
        assert_eq!(log.branches.len(), 0);
    }

    #[test]
    fn state_buffer_blend_forced_roundtrip() {
        let specs = vec![
            (8, false, true, Logic4::from_u64(8, false, 0x21)),
            (8, false, false, Logic4::from_u64(8, false, 0x10)),
            (
                80,
                false,
                true,
                Logic4::from_u128(80, false, 0x1122_3344_5566_7788_99AA),
            ),
        ];
        let mut buf = StateBuffer::from_inits(&specs);

        // Invalid signal returns None.
        assert_eq!(buf.blend_forced(99, &Logic4::zero(8, false)), None);

        // Unforced fast path preserves driven value and applies layout coercion.
        let drv_25 = Logic4::from_u64(8, false, 0x25);
        assert_eq!(buf.blend_forced(0, &drv_25), Some(drv_25.clone()));
        assert_eq!(
            buf.blend_forced(1, &Logic4::all_x(8, false)),
            Some(Logic4::zero(8, false))
        );

        // Active force overrides driven overlay while leaving read_driven intact.
        let forced_xz = Logic4::from_u64(8, false, 0xA5);
        assert_eq!(buf.force(0, &forced_xz), Some(true));
        assert_eq!(buf.blend_forced(0, &drv_25), Some(forced_xz));
        assert_eq!(buf.read_driven(0), Some(Logic4::from_u64(8, false, 0x21)));

        // 4-state X/Z force planes are preserved by blend_forced.
        let forced_x = Logic4::all_x(8, false);
        assert_eq!(buf.force(0, &forced_x), Some(true));
        assert_eq!(buf.blend_forced(0, &drv_25), Some(forced_x));

        // Release restores unforced overlay blending.
        assert_eq!(buf.release(0), Some(true));
        assert_eq!(buf.blend_forced(0, &drv_25), Some(drv_25));

        // Wide (>64-bit) signal blending keeps top unused word bits masked.
        let wide_forced = Logic4::from_u128(80, false, 0xDEAD_BEEF_CAFE_BABE_0123);
        let wide_drv = Logic4::from_u128(80, false, 0x0102_0304_0506_0708_090A);
        assert_eq!(buf.force(2, &wide_forced), Some(true));
        assert_eq!(buf.blend_forced(2, &wide_drv), Some(wide_forced));
        assert_eq!(buf.release(2), Some(true));
        assert_eq!(buf.blend_forced(2, &wide_drv), Some(wide_drv));
    }

    #[test]
    fn to_vcd_bits_ieee_compaction() {
        // 1-bit scalars always emit their single bit character.
        assert_eq!(Logic4::zero(1, false).to_vcd_bits(), "0");
        assert_eq!(Logic4::from_bool(true).to_vcd_bits(), "1");
        assert_eq!(Logic4::all_x(1, false).to_vcd_bits(), "x");
        assert_eq!(Logic4::all_z(1, false).to_vcd_bits(), "z");

        // Multi-bit vectors preserve the IEEE 1364-2005 §18.2.1 Table 18-1 left-extension bit.
        let cases = [
            ("4'b0000", "0"),
            ("4'b0010", "10"),
            ("4'b0001", "1"),
            ("4'b1111", "1111"),
            ("4'b0zz1", "0zz1"),
            ("4'b0x10", "0x10"),
            ("4'b00x1", "0x1"),
            ("4'bzzzz", "z"),
            ("4'bzz10", "z10"),
            ("4'bz010", "z010"),
            ("4'bxxxx", "x"),
            ("4'bxx10", "x10"),
            ("4'bx101", "x101"),
            ("8'bxz10_xz10", "xz10xz10"),
        ];
        for (lit, expected) in cases {
            assert_eq!(
                Logic4::parse_sv_literal(lit)
                    .map(|v| v.to_vcd_bits())
                    .as_deref(),
                Some(expected),
                "unexpected VCD compaction for {lit}"
            );
        }
    }

    #[test]
    fn effective_word_and_read_effective_words_forced_blending() {
        let init_40 = Logic4::from_u64(40, false, 0xAB_1234_5678);
        let init_8 = Logic4::parse_sv_literal("8'b10zx_01xz").unwrap();
        let mut buf = StateBuffer::from_inits(&[
            (40, false, true, init_40.clone()),
            (8, false, true, init_8),
        ]);

        let lay0 = buf.layout(0).unwrap();
        assert_eq!(lay0.word_range(), 0..2);
        assert_eq!(lay0.top_mask(), 0xFF);
        let lay1 = buf.layout(1).unwrap();
        assert_eq!(lay1.word_range(), 2..3);
        assert_eq!(lay1.top_mask(), 0xFF);

        // Unforced fast path matches driven words and Logic4::read.
        let mut out_val = [0u32; 2];
        let mut out_xz = [0u32; 2];
        assert_eq!(
            buf.read_effective_words(0, &mut out_val, &mut out_xz),
            Some(2)
        );
        assert_eq!(out_val, [0x1234_5678, 0xAB]);
        assert_eq!(out_xz, [0, 0]);
        assert_eq!(buf.effective_word(0), Some((0x1234_5678, 0)));
        assert_eq!(buf.effective_word(1), Some((0xAB, 0)));

        // Signal 1 has X/Z bits: X=(0,1), Z=(1,1).
        let (v2, x2) = buf.effective_word(2).unwrap();
        assert_eq!((v2, x2), (buf.val_words()[2], buf.xz_words()[2]));
        assert_ne!(x2, 0);

        // Force signal 0 with mixed known/X/Z 40-bit value; driven write updates underlying plane only.
        let forced_40 = Logic4::from_planes(
            40,
            false,
            vec![0xDEAD_BEEF, 0x0000_005A],
            vec![0x000F_0000, 0x0000_000F],
        );
        assert_eq!(buf.force(0, &forced_40), Some(true));
        assert_eq!(buf.force_mask_words()[0], u32::MAX);
        assert_eq!(buf.force_mask_words()[1], 0xFF);
        assert_eq!(buf.force_val_words()[0], 0xDEAD_BEEF);
        assert_eq!(buf.force_xz_words()[1], 0x0F);

        let new_drv = Logic4::from_u64(40, false, 0xCD_8765_4321);
        assert_eq!(buf.write(0, &new_drv), Some(false));

        assert_eq!(
            buf.read_effective_words(0, &mut out_val, &mut out_xz),
            Some(2)
        );
        let expected_read = buf.read(0).unwrap();
        assert_eq!(out_val, expected_read.val_words());
        assert_eq!(out_xz, expected_read.xz_words());
        assert_eq!(buf.effective_word(0), Some((out_val[0], out_xz[0])));
        assert_eq!(buf.effective_word(1), Some((out_val[1], out_xz[1])));

        // Release restores the latest driven value.
        assert_eq!(buf.release(0), Some(true));
        assert_eq!(
            buf.read_effective_words(0, &mut out_val, &mut out_xz),
            Some(2)
        );
        assert_eq!(out_val, [0x8765_4321, 0xCD]);
        assert_eq!(out_xz, [0, 0]);

        // Bounds checks: OOB word_idx, OOB signal, and undersized output slices return None.
        assert_eq!(buf.effective_word(99), None);
        assert_eq!(
            buf.read_effective_words(99, &mut out_val, &mut out_xz),
            None
        );
        let mut short = [0u32; 1];
        assert_eq!(buf.read_effective_words(0, &mut short, &mut out_xz), None);
        assert_eq!(buf.read_effective_words(0, &mut out_val, &mut short), None);
    }

    #[test]
    fn effective_word_and_read_effective_words_partial_bit_force_mask() {
        let mut buf = StateBuffer::from_inits(&[
            (8, false, true, Logic4::from_u64(8, false, 0x5A)),
            (40, false, true, Logic4::from_u64(40, false, 0xAB_1234_5678)),
        ]);

        let lay0 = buf.layout(0).unwrap();
        assert_eq!(lay0.word_range(), 0..1);
        let lay1 = buf.layout(1).unwrap();
        assert_eq!(lay1.word_range(), 1..3);

        // Signal 0: partial nibble force on [3:0] with stray unmasked bits in force_val/force_xz.
        buf.force_mask[0] = 0x0F;
        buf.force_val[0] = 0xF5;
        buf.force_xz[0] = 0xF3;

        assert_eq!(buf.effective_word(0), Some((0x55, 0x03)));
        let mut v1 = [0u32; 1];
        let mut x1 = [0u32; 1];
        assert_eq!(buf.read_effective_words(0, &mut v1, &mut x1), Some(1));
        assert_eq!(v1, [0x55]);
        assert_eq!(x1, [0x03]);
        let r0 = buf.read(0).unwrap();
        assert_eq!(r0.val_words(), &[0x55]);
        assert_eq!(r0.xz_words(), &[0x03]);

        let blended = buf
            .blend_forced(0, &Logic4::from_u64(8, false, 0xA0))
            .unwrap();
        assert_eq!(blended.val_words(), &[0xA5]);
        assert_eq!(blended.xz_words(), &[0x03]);
        assert!(buf.is_forced(0));
        assert!(buf.has_unknown(0));

        // Writing only forced bits [3:0] updates driven plane without changing effective value.
        assert_eq!(buf.write(0, &Logic4::from_u64(8, false, 0x5F)), Some(false));
        assert_eq!(buf.read_driven(0).unwrap().val_words(), &[0x5F]);
        assert_eq!(buf.effective_word(0), Some((0x55, 0x03)));

        // Writing unforced bits [7:4] changes effective value while preserving forced [3:0].
        assert_eq!(buf.write(0, &Logic4::from_u64(8, false, 0xC0)), Some(true));
        assert_eq!(buf.effective_word(0), Some((0xC5, 0x03)));
        assert_eq!(buf.read_effective_words(0, &mut v1, &mut x1), Some(1));
        assert_eq!(v1, [0xC5]);
        assert_eq!(x1, [0x03]);

        // Signal 1 (40-bit, words 1..3): partial mask in word 0 + stray bits in unforced word 1.
        buf.force_mask[1] = 0x0000_00F0;
        buf.force_val[1] = 0xDEAD_BEEF;
        buf.force_xz[1] = 0xFFFF_FF30;
        buf.force_mask[2] = 0;
        buf.force_val[2] = 0xFFFF;
        buf.force_xz[2] = 0xFFFF;

        let mut v2 = [0u32; 2];
        let mut x2 = [0u32; 2];
        assert_eq!(buf.read_effective_words(1, &mut v2, &mut x2), Some(2));
        assert_eq!(v2, [0x1234_56E8, 0xAB]);
        assert_eq!(x2, [0x30, 0]);
        assert_eq!(buf.effective_word(1), Some((v2[0], x2[0])));
        assert_eq!(buf.effective_word(2), Some((v2[1], x2[1])));
        let r1 = buf.read(1).unwrap();
        assert_eq!(r1.val_words(), &v2);
        assert_eq!(r1.xz_words(), &x2);

        // Signal 1: unforced word 0 (with stray bits), partial low nibble in top word.
        buf.force_mask[1] = 0;
        buf.force_mask[2] = 0x0F;
        buf.force_val[2] = 0xF5;
        buf.force_xz[2] = 0xF3;

        assert_eq!(buf.read_effective_words(1, &mut v2, &mut x2), Some(2));
        assert_eq!(v2, [0x1234_5678, 0xA5]);
        assert_eq!(x2, [0, 0x03]);
        assert_eq!(buf.effective_word(1), Some((v2[0], x2[0])));
        assert_eq!(buf.effective_word(2), Some((v2[1], x2[1])));
        let r1b = buf.read(1).unwrap();
        assert_eq!(r1b.val_words(), &v2);
        assert_eq!(r1b.xz_words(), &x2);

        // Releasing restores full driven planes and clears force flags.
        assert_eq!(buf.release(0), Some(true));
        assert_eq!(buf.release(1), Some(true));
        assert!(!buf.is_forced(0));
        assert!(!buf.is_forced(1));
        assert_eq!(buf.read(0).unwrap().val_words(), &[0xC0]);
        assert_eq!(buf.read(0).unwrap().xz_words(), &[0]);
        assert_eq!(buf.read(1).unwrap().val_words(), &[0x1234_5678, 0xAB]);
        assert_eq!(buf.read(1).unwrap().xz_words(), &[0, 0]);
    }
}
