//! Pure safe Rust marshaling between `svrun` 4-state planar [`Logic4`] and IEEE 1800-2023
//! Annex I `svBitVecVal` / `svLogicVecVal` canonical representations.

use svrun::{Bit4, Logic4};

/// IEEE 1800-2023 Annex I `svLogic` scalar encodings (`sv_0`, `sv_1`, `sv_z`, `sv_x`).
pub const SV_0: u8 = 0;
/// IEEE 1800-2023 `sv_1`.
pub const SV_1: u8 = 1;
/// IEEE 1800-2023 `sv_z`.
pub const SV_Z: u8 = 2;
/// IEEE 1800-2023 `sv_x`.
pub const SV_X: u8 = 3;

/// Mirror of IEEE 1800-2023 `s_vpi_vecval` / `svLogicVecVal` (32-bit chunk).
#[repr(C)]
#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
pub struct SvLogicVecVal {
    /// IEEE `aval` bit plane (`0`=0/Z, `1`=1/X).
    pub aval: u32,
    /// IEEE `bval` control plane (`0`=0/1, `1`=Z/X).
    pub bval: u32,
}

/// Converts a [`Bit4`] to IEEE 1800-2023 `svLogic` (`sv_0=0, sv_1=1, sv_z=2, sv_x=3`).
#[must_use]
pub const fn bit4_to_sv_logic(b: Bit4) -> u8 {
    match b {
        Bit4::Zero => SV_0,
        Bit4::One => SV_1,
        Bit4::Z => SV_Z,
        Bit4::X => SV_X,
    }
}

/// Converts an IEEE 1800-2023 `svLogic` byte into [`Bit4`].
#[must_use]
pub const fn sv_logic_to_bit4(v: u8) -> Bit4 {
    match v & 0b11 {
        SV_0 => Bit4::Zero,
        SV_1 => Bit4::One,
        SV_Z => Bit4::Z,
        _ => Bit4::X,
    }
}

/// Returns the number of 32-bit chunks needed for a packed vector of `width` bits.
#[must_use]
pub const fn packed_word_count(width: u32) -> usize {
    let w = if width == 0 { 1 } else { width };
    w.div_ceil(32) as usize
}

/// Packs a [`Logic4`] into canonical IEEE 1800 2-state `svBitVecVal` 32-bit words.
#[must_use]
pub fn logic4_to_sv_bit_vec(val: &Logic4, width: u32) -> Vec<u32> {
    let nwords = packed_word_count(width);
    let two = val.resize(width, val.is_signed()).to_two_state();
    let mut out = vec![0u32; nwords];
    for (dst, &src) in out.iter_mut().zip(two.val_words().iter()) {
        *dst = src;
    }
    mask_top_word(&mut out, width);
    out
}

/// Unpacks canonical IEEE 1800 2-state `svBitVecVal` words into a 2-state [`Logic4`].
#[must_use]
pub fn sv_bit_vec_to_logic4(words: &[u32], width: u32, signed: bool) -> Logic4 {
    let nwords = packed_word_count(width);
    let mut val = vec![0u32; nwords];
    for (dst, &src) in val.iter_mut().zip(words.iter()) {
        *dst = src;
    }
    mask_top_word(&mut val, width);
    Logic4::from_planes(width.max(1), signed, val, vec![0u32; nwords])
}

/// Packs a [`Logic4`] into canonical IEEE 1800 4-state `svLogicVecVal` (`aval`/`bval`) chunks.
///
/// Exact planar mapping:
/// - `svrun` uses `(val, xz)`: `0=(0,0), 1=(1,0), X=(0,1), Z=(1,1)`
/// - IEEE 1800 uses `(aval, bval)`: `0=(0,0), 1=(1,0), Z=(0,1), X=(1,1)`
/// - Therefore `aval = val ^ xz` and `bval = xz` in O(1) per 32-bit word!
#[must_use]
pub fn logic4_to_sv_logic_vec(val: &Logic4, width: u32) -> Vec<SvLogicVecVal> {
    let nwords = packed_word_count(width);
    let resized = val.resize(width, val.is_signed());
    let v_words = resized.val_words();
    let xz_words = resized.xz_words();
    let mut out = vec![SvLogicVecVal::default(); nwords];
    for (i, slot) in out.iter_mut().enumerate() {
        let v = v_words.get(i).copied().unwrap_or(0);
        let xz = xz_words.get(i).copied().unwrap_or(0);
        *slot = SvLogicVecVal {
            aval: v ^ xz,
            bval: xz,
        };
    }
    mask_top_logic_word(&mut out, width);
    out
}

/// Unpacks canonical IEEE 1800 4-state `svLogicVecVal` chunks into a [`Logic4`].
///
/// Inverse O(1) planar mapping: `val = aval ^ bval`, `xz = bval`.
#[must_use]
pub fn sv_logic_vec_to_logic4(words: &[SvLogicVecVal], width: u32, signed: bool) -> Logic4 {
    let nwords = packed_word_count(width);
    let mut val = vec![0u32; nwords];
    let mut xz = vec![0u32; nwords];
    for i in 0..nwords {
        let chunk = words.get(i).copied().unwrap_or_default();
        val[i] = chunk.aval ^ chunk.bval;
        xz[i] = chunk.bval;
    }
    mask_top_word(&mut val, width);
    mask_top_word(&mut xz, width);
    Logic4::from_planes(width.max(1), signed, val, xz)
}

fn mask_top_word(words: &mut [u32], width: u32) {
    let rem = width.max(1) % 32;
    if rem != 0 {
        if let Some(last) = words.last_mut() {
            *last &= (1u32 << rem) - 1;
        }
    }
}

fn mask_top_logic_word(words: &mut [SvLogicVecVal], width: u32) {
    let rem = width.max(1) % 32;
    if rem != 0 {
        if let Some(last) = words.last_mut() {
            let mask = (1u32 << rem) - 1;
            last.aval &= mask;
            last.bval &= mask;
        }
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn planar_four_state_roundtrip_all_states() {
        let mut l = Logic4::zero(68, false);
        l.set_bit(0, Bit4::Zero);
        l.set_bit(1, Bit4::One);
        l.set_bit(2, Bit4::X);
        l.set_bit(3, Bit4::Z);
        l.set_bit(31, Bit4::X);
        l.set_bit(32, Bit4::Z);
        l.set_bit(63, Bit4::One);
        l.set_bit(67, Bit4::X);

        let vec = logic4_to_sv_logic_vec(&l, 68);
        assert_eq!(vec.len(), 3);
        // Verify exact IEEE 1800 aval/bval encoding on bits 0..4:
        // bit 0 = 0 => (a=0,b=0), bit 1 = 1 => (a=1,b=0), bit 2 = X => (a=1,b=1), bit 3 = Z => (a=0,b=1)
        assert_eq!(vec[0].aval & 0xF, 0b0110);
        assert_eq!(vec[0].bval & 0xF, 0b1100);

        let back = sv_logic_vec_to_logic4(&vec, 68, false);
        assert_eq!(back, l);
    }
}
