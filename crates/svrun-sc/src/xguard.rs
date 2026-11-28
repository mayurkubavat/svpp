//! Automatic SystemVerilog-to-SystemC two-state X-guard inspection and coercion.
//!
//! On every four-state SystemVerilog (`0`/`1`/`X`/`Z`) to two-state SystemC
//! (`bool`, `sc_uint`, `sc_int`, `sc_bv`, or TLM-2.0 payload readback) boundary
//! crossing, this module inspects the effective `xz_words` plane (respecting
//! active `force` overrides and masked by `top_word_mask`), records a
//! deterministic [`XGuardEvent`] whenever unknown bits are present, and coerces
//! `X`/`Z` bits to `0` (`val & !xz`) before crossing FFI.

#![forbid(unsafe_code)]

use svrun::ir::SignalId;
use svrun::value::{top_word_mask, word_count};
use svrun::{logic4_to_wave_value, Logic4, StateBuffer};
use svrun_wavedb::XGuardViolation;

use crate::bindings::ScPortType;
use crate::error::{ScError, ScResult};

/// Default maximum number of bit indices retained in [`XGuardEvent::xz_bits`].
pub const DEFAULT_MAX_XZ_BITS: usize = 256;

/// Summary of unknown (`X`/`Z`) bits observed in planar `(val, xz)` words.
#[derive(Clone, Debug, PartialEq, Eq)]
pub struct XGuardWordSummary {
    /// True if at least one bit was `X` (`val=0, xz=1`).
    pub has_x: bool,
    /// True if at least one bit was `Z` (`val=1, xz=1`).
    pub has_z: bool,
    /// Total number of `X` or `Z` bits in the masked vector.
    pub xz_bit_count: u32,
    /// Ascending 0-based bit indices containing `X` or `Z`.
    pub xz_bits: Vec<u32>,
}

/// Deterministic violation record emitted when an SV→SC two-state crossing carries `X` or `Z`.
#[derive(Clone, Debug, PartialEq, Eq)]
pub struct XGuardEvent {
    /// Simulation tick (or picosecond timestamp, depending on caller context) of the crossing.
    pub time: u64,
    /// Delta-cycle counter within `time`.
    pub delta: u64,
    /// Hierarchical SystemVerilog signal path.
    pub signal_path: String,
    /// Destination SystemC port or TLM target endpoint name.
    pub sc_port: String,
    /// Target SystemC port type, or `None` for TLM payload readbacks.
    pub port_type: Option<ScPortType>,
    /// Effective 4-state SystemVerilog value observed at the boundary.
    pub value: Logic4,
    /// Coerced 2-state value (`X`/`Z -> 0`) sent across the FFI boundary.
    pub coerced_value: Logic4,
    /// True if at least one bit in [`Self::value`] was `X`.
    pub has_x: bool,
    /// True if at least one bit in [`Self::value`] was `Z`.
    pub has_z: bool,
    /// Total count of `X` or `Z` bits in [`Self::value`].
    pub xz_bit_count: u32,
    /// Ascending 0-based unknown bit indices.
    pub xz_bits: Vec<u32>,
}

impl XGuardEvent {
    /// Formats [`Self::xz_bits`] as a comma-separated ascending bit-index string.
    #[must_use]
    pub fn format_xz_bits(&self) -> String {
        self.xz_bits
            .iter()
            .map(u32::to_string)
            .collect::<Vec<_>>()
            .join(",")
    }

    /// Converts this X-guard event into an `svrun_wavedb::XGuardViolation` evidence entry.
    #[must_use]
    pub fn to_wavedb_violation(&self, ref_signal: &str) -> XGuardViolation {
        let wave_val = logic4_to_wave_value(&self.value, false);
        XGuardViolation {
            time: self.time,
            ref_signal: ref_signal.to_string(),
            dut_signal: self.signal_path.clone(),
            dut_value: wave_val.format_compact_sv(),
            has_x: self.has_x,
            has_z: self.has_z,
            xz_bit_count: self.xz_bit_count,
            xz_bits: self.xz_bits.iter().copied().take(16).collect(),
        }
    }
}

/// Deterministic ordered log of [`XGuardEvent`] violations captured during co-simulation.
#[derive(Clone, Debug, Default, PartialEq, Eq)]
pub struct XGuardLog {
    events: Vec<XGuardEvent>,
}

impl XGuardLog {
    /// Creates an empty [`XGuardLog`].
    #[must_use]
    pub fn new() -> Self {
        Self::default()
    }

    /// Appends a captured [`XGuardEvent`] to the log.
    pub fn record(&mut self, event: XGuardEvent) {
        self.events.push(event);
    }

    /// Returns all recorded events in chronological capture order.
    #[must_use]
    pub fn events(&self) -> &[XGuardEvent] {
        &self.events
    }

    /// Removes and returns all recorded events, leaving the log empty.
    pub fn drain(&mut self) -> Vec<XGuardEvent> {
        std::mem::take(&mut self.events)
    }

    /// Clears all recorded events.
    pub fn clear(&mut self) {
        self.events.clear();
    }

    /// Returns the number of recorded X-guard events.
    #[must_use]
    pub fn len(&self) -> usize {
        self.events.len()
    }

    /// Returns `true` if no X-guard events have been recorded.
    #[must_use]
    pub fn is_empty(&self) -> bool {
        self.events.is_empty()
    }

    /// Converts all recorded events into `svrun_wavedb::XGuardViolation` entries.
    #[must_use]
    pub fn to_wavedb_violations(&self) -> Vec<XGuardViolation> {
        self.events
            .iter()
            .map(|ev| ev.to_wavedb_violation(&ev.sc_port))
            .collect()
    }
}

/// Inspects planar `(val_words, xz_words)` for `X` or `Z` bits up to `width`.
///
/// Unused bits above `width` in the top word are masked out via [`top_word_mask`].
/// Returns `None` when every valid bit is known (`0` or `1`).
#[must_use]
pub fn inspect_planar_words(
    val_words: &[u32],
    xz_words: &[u32],
    width: u32,
    max_bit_indices: usize,
) -> Option<XGuardWordSummary> {
    let w = width.max(1);
    let nwords = word_count(w);
    let top_mask = top_word_mask(w);

    let mut has_x = false;
    let mut has_z = false;
    let mut xz_bit_count = 0u32;
    let mut xz_bits = Vec::new();

    for wi in 0..nwords {
        let mask = if wi + 1 == nwords { top_mask } else { u32::MAX };
        let v = val_words.get(wi).copied().unwrap_or(0) & mask;
        let mut x = xz_words.get(wi).copied().unwrap_or(0) & mask;
        if x == 0 {
            continue;
        }
        has_x |= (!v & x) != 0;
        has_z |= (v & x) != 0;
        xz_bit_count = xz_bit_count.saturating_add(x.count_ones());

        let base_bit = (wi as u32).saturating_mul(32);
        while x != 0 && xz_bits.len() < max_bit_indices {
            let bit = x.trailing_zeros();
            xz_bits.push(base_bit + bit);
            x &= x - 1;
        }
    }

    if xz_bit_count == 0 {
        None
    } else {
        Some(XGuardWordSummary {
            has_x,
            has_z,
            xz_bit_count,
            xz_bits,
        })
    }
}

/// Coerces `X` and `Z` bits to `0` (`val & !xz`, `xz = 0`) in place and masks unused top bits.
pub fn coerce_planar_words_in_place(val_words: &mut [u32], xz_words: &mut [u32], width: u32) {
    let w = width.max(1);
    let nwords = word_count(w);
    let top_mask = top_word_mask(w);

    for wi in 0..nwords {
        let mask = if wi + 1 == nwords { top_mask } else { u32::MAX };
        let x = xz_words.get(wi).copied().unwrap_or(0) & mask;
        if let Some(vw) = val_words.get_mut(wi) {
            *vw = (*vw & !x) & mask;
        }
        if let Some(xw) = xz_words.get_mut(wi) {
            *xw = 0;
        }
    }
}

/// Reads effective (post-`force`) planar words for `signal` from `state`, enforcing a
/// two-state X-guard when `enforce_two_state` is `true` (or when `port_type` is two-state).
///
/// When `enforce_two_state` is `true` and `eff_xz != 0`:
/// - `out_val` receives the `X/Z -> 0` coerced words (and `out_xz` is zeroed).
/// - Returns `Ok((true, Some(XGuardEvent)))`.
///
/// When `enforce_two_state` is `false` (4-state ports such as `ScLv`/`ScLogic`):
/// - `out_val` and `out_xz` receive the masked effective 4-state planes verbatim.
/// - Returns `Ok((false, None))`.
#[allow(clippy::too_many_arguments)]
pub fn read_and_guard_signal(
    state: &StateBuffer,
    signal: SignalId,
    signal_path: &str,
    sc_port: &str,
    port_type: Option<ScPortType>,
    time: u64,
    delta: u64,
    enforce_two_state: bool,
    out_val: &mut Vec<u32>,
    out_xz: &mut Vec<u32>,
) -> ScResult<(bool, Option<XGuardEvent>)> {
    let lay = state.layout(signal.0 as usize).ok_or_else(|| {
        ScError::InvalidConfig(format!(
            "signal ID {} ({signal_path}) out of bounds in StateBuffer",
            signal.0
        ))
    })?;

    out_val.resize(lay.word_len, 0);
    out_xz.resize(lay.word_len, 0);
    let copied = state
        .read_effective_words(signal.0 as usize, out_val, out_xz)
        .ok_or_else(|| {
            ScError::Runtime(format!(
                "failed to read effective words for signal `{signal_path}`"
            ))
        })?;
    debug_assert_eq!(copied, lay.word_len);

    let top_mask = lay.top_mask();
    if let Some(last) = out_val.last_mut() {
        *last &= top_mask;
    }
    if let Some(last) = out_xz.last_mut() {
        *last &= top_mask;
    }

    let summary = inspect_planar_words(out_val, out_xz, lay.width, DEFAULT_MAX_XZ_BITS);
    if !enforce_two_state {
        return Ok((false, None));
    }

    let Some(summary) = summary else {
        return Ok((false, None));
    };

    let raw_val = Logic4::from_planes(lay.width, lay.signed, out_val.clone(), out_xz.clone());
    coerce_planar_words_in_place(out_val, out_xz, lay.width);
    let coerced_val = Logic4::from_planes(lay.width, lay.signed, out_val.clone(), out_xz.clone());

    let event = XGuardEvent {
        time,
        delta,
        signal_path: signal_path.to_string(),
        sc_port: sc_port.to_string(),
        port_type,
        value: raw_val,
        coerced_value: coerced_val,
        has_x: summary.has_x,
        has_z: summary.has_z,
        xz_bit_count: summary.xz_bit_count,
        xz_bits: summary.xz_bits,
    };
    Ok((true, Some(event)))
}

/// Reads an SV signal for a TLM-2.0 two-state readback payload, enforcing the SV→TLM X-guard.
///
/// Any `X`/`Z` bit on the SV signal is coerced to `0` in the returned little-endian byte
/// buffer and recorded into `xguard_log`.
#[allow(clippy::too_many_arguments)]
pub fn read_sv_signal_for_tlm(
    state: &StateBuffer,
    signal: SignalId,
    signal_path: &str,
    tlm_target_name: &str,
    time: u64,
    delta: u64,
    byte_len: usize,
    xguard_log: &mut XGuardLog,
) -> ScResult<Vec<u8>> {
    let mut val_words = Vec::new();
    let mut xz_words = Vec::new();
    let (_, event) = read_and_guard_signal(
        state,
        signal,
        signal_path,
        tlm_target_name,
        None,
        time,
        delta,
        true,
        &mut val_words,
        &mut xz_words,
    )?;
    if let Some(ev) = event {
        xguard_log.record(ev);
    }

    let mut bytes = vec![0u8; byte_len];
    for (i, byte) in bytes.iter_mut().enumerate() {
        let word_idx = i / 4;
        let shift = (i % 4) * 8;
        let word = val_words.get(word_idx).copied().unwrap_or(0);
        *byte = ((word >> shift) & 0xFF) as u8;
    }
    Ok(bytes)
}
