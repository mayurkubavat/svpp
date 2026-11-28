//! Planar `StateBuffer` ↔ SystemC port bindings and module adapter bridge.
//!
//! Translates between `svrun`'s flat planar `(val, xz)` words (`0=(0,0)`,
//! `1=(1,0)`, `X=(0,1)`, `Z=(1,1)`) and IEEE 1666 SystemC port types (`bool`,
//! `sc_uint<W>`, `sc_int<W>`, `sc_bv<W>`, `sc_lv<W>`, `sc_logic`) with exact
//! `m_data = val ^ xz`, `m_ctrl = xz` mapping and automatic SV→SC 2-state
//! X-guards.

#![forbid(unsafe_code)]

use svrun::ir::{SignalId, SimDesign};
use svrun::value::{top_word_mask, word_count};
use svrun::{Bit4, Logic4, StateBuffer};

use crate::error::{ScError, ScResult};
#[cfg(svrun_has_systemc)]
use crate::ffi;
use crate::runtime::ScRuntime;
#[cfg(svrun_has_systemc)]
use crate::xguard;
use crate::xguard::{XGuardEvent, XGuardLog};

/// Supported SystemC port channel types for planar `StateBuffer` bindings.
#[derive(Clone, Copy, Debug, PartialEq, Eq, Hash)]
pub enum ScPortType {
    /// Two-state 1-bit `bool` (`sc_in<bool>` / `sc_out<bool>`).
    Bool,
    /// Two-state unsigned `sc_dt::sc_uint<W>` (`1 <= W <= 64`).
    ScUint(u32),
    /// Two-state signed `sc_dt::sc_int<W>` (`1 <= W <= 64`).
    ScInt(u32),
    /// Two-state arbitrary-width bit-vector `sc_dt::sc_bv<W>` (`W >= 1`).
    ScBv(u32),
    /// Four-state arbitrary-width logic-vector `sc_dt::sc_lv<W>` (`W >= 1`).
    ScLv(u32),
    /// Four-state 1-bit `sc_dt::sc_logic`.
    ScLogic,
}

impl ScPortType {
    /// Returns the bit width of this SystemC port type (`1` for `Bool`/`ScLogic`).
    #[must_use]
    pub const fn width(self) -> u32 {
        match self {
            Self::Bool | Self::ScLogic => 1,
            Self::ScUint(w) | Self::ScInt(w) | Self::ScBv(w) | Self::ScLv(w) => w,
        }
    }

    /// Returns `true` for two-state SystemC port types that require SV→SC X-guards.
    #[must_use]
    pub const fn is_two_state(self) -> bool {
        matches!(
            self,
            Self::Bool | Self::ScUint(_) | Self::ScInt(_) | Self::ScBv(_)
        )
    }

    /// Returns `true` for signed SystemC port types (`ScInt`).
    #[must_use]
    pub const fn is_signed(self) -> bool {
        matches!(self, Self::ScInt(_))
    }

    /// Returns the number of 32-bit planar words required for this port's width.
    #[must_use]
    pub const fn word_len(self) -> usize {
        word_count(self.width())
    }

    /// Validates port width invariants.
    pub fn validate(self) -> ScResult<()> {
        match self {
            Self::Bool | Self::ScLogic => Ok(()),
            Self::ScUint(w) if (1..=64).contains(&w) => Ok(()),
            Self::ScUint(w) => Err(ScError::InvalidConfig(format!(
                "sc_uint<{w}> width must be in 1..=64"
            ))),
            Self::ScInt(w) if (1..=64).contains(&w) => Ok(()),
            Self::ScInt(w) => Err(ScError::InvalidConfig(format!(
                "sc_int<{w}> width must be in 1..=64"
            ))),
            Self::ScBv(w) if w >= 1 => Ok(()),
            Self::ScBv(w) => Err(ScError::InvalidConfig(format!(
                "sc_bv<{w}> width must be >= 1"
            ))),
            Self::ScLv(w) if w >= 1 => Ok(()),
            Self::ScLv(w) => Err(ScError::InvalidConfig(format!(
                "sc_lv<{w}> width must be >= 1"
            ))),
        }
    }

    #[cfg(svrun_has_systemc)]
    pub(crate) const fn to_raw_kind(self) -> i32 {
        match self {
            Self::Bool => 0,
            Self::ScUint(_) => 1,
            Self::ScInt(_) => 2,
            Self::ScBv(_) => 3,
            Self::ScLv(_) => 4,
            Self::ScLogic => 5,
        }
    }

    #[cfg(svrun_has_systemc)]
    pub(crate) const fn from_raw(kind: i32, width: u32) -> Option<Self> {
        match kind {
            0 => Some(Self::Bool),
            1 => Some(Self::ScUint(width)),
            2 => Some(Self::ScInt(width)),
            3 => Some(Self::ScBv(width)),
            4 => Some(Self::ScLv(width)),
            5 => Some(Self::ScLogic),
            _ => None,
        }
    }
}

/// Direction of a signal binding between SystemVerilog and SystemC.
#[derive(Clone, Copy, Debug, PartialEq, Eq, Hash)]
pub enum BindingDirection {
    /// Driven by SystemVerilog (`StateBuffer`), sampled by SystemC (`sc_in`).
    SvToSc,
    /// Driven by SystemC (`sc_out`), written back to SystemVerilog (`Kernel::commit_external_writes`).
    ScToSv,
    /// Bidirectional (`sc_inout`).
    InOut,
}

impl BindingDirection {
    /// Returns `true` if data flows from SystemVerilog to SystemC.
    #[must_use]
    pub const fn allows_sv_to_sc(self) -> bool {
        matches!(self, Self::SvToSc | Self::InOut)
    }

    /// Returns `true` if data flows from SystemC to SystemVerilog.
    #[must_use]
    pub const fn allows_sc_to_sv(self) -> bool {
        matches!(self, Self::ScToSv | Self::InOut)
    }

    #[cfg(svrun_has_systemc)]
    pub(crate) const fn to_raw(self) -> i32 {
        match self {
            Self::SvToSc => 0,
            Self::ScToSv => 1,
            Self::InOut => 2,
        }
    }

    #[cfg(svrun_has_systemc)]
    pub(crate) const fn from_raw(raw: i32) -> Option<Self> {
        match raw {
            0 => Some(Self::SvToSc),
            1 => Some(Self::ScToSv),
            2 => Some(Self::InOut),
            _ => None,
        }
    }
}

/// Declarative binding specification between a SystemVerilog signal and a SystemC port.
#[derive(Clone, Debug, PartialEq, Eq)]
pub struct PortBindingSpec {
    /// Full hierarchical SystemVerilog signal path (e.g. `"tb.u_dut.din"`).
    pub sv_path: String,
    /// Bound SystemC port name (e.g. `"din"`).
    pub sc_port: String,
    /// Signal flow direction.
    pub direction: BindingDirection,
    /// SystemC port channel type and width.
    pub port_type: ScPortType,
}

/// Converts `svrun` planar `(val, xz)` words into SystemC `sc_lv` `(m_data, m_ctrl)` words.
///
/// Mapping: `m_ctrl = xz & mask`, `m_data = (val ^ xz) & mask`, clearing unused MSB bits.
pub fn sv_to_sc_lv_words(
    val_words: &[u32],
    xz_words: &[u32],
    width: u32,
    out_data: &mut Vec<u32>,
    out_ctrl: &mut Vec<u32>,
) {
    let w = width.max(1);
    let nwords = word_count(w);
    let top_mask = top_word_mask(w);
    out_data.resize(nwords, 0);
    out_ctrl.resize(nwords, 0);

    for wi in 0..nwords {
        let mask = if wi + 1 == nwords { top_mask } else { u32::MAX };
        let v = val_words.get(wi).copied().unwrap_or(0) & mask;
        let x = xz_words.get(wi).copied().unwrap_or(0) & mask;
        out_data[wi] = (v ^ x) & mask;
        out_ctrl[wi] = x;
    }
}

/// Converts SystemC `sc_lv` `(m_data, m_ctrl)` words back into `svrun` planar `(val, xz)` words.
///
/// Inverse mapping: `xz = m_ctrl & mask`, `val = (m_data ^ m_ctrl) & mask`.
pub fn sc_lv_to_sv_words(
    data_words: &[u32],
    ctrl_words: &[u32],
    width: u32,
    out_val: &mut Vec<u32>,
    out_xz: &mut Vec<u32>,
) {
    let w = width.max(1);
    let nwords = word_count(w);
    let top_mask = top_word_mask(w);
    out_val.resize(nwords, 0);
    out_xz.resize(nwords, 0);

    for wi in 0..nwords {
        let mask = if wi + 1 == nwords { top_mask } else { u32::MAX };
        let d = data_words.get(wi).copied().unwrap_or(0) & mask;
        let c = ctrl_words.get(wi).copied().unwrap_or(0) & mask;
        out_val[wi] = (d ^ c) & mask;
        out_xz[wi] = c;
    }
}

/// Encodes a single `svrun::Bit4` into the SystemC `sc_dt::sc_logic_value_t` discriminant
/// (`Log_0=0, Log_1=1, Log_Z=2, Log_X=3`).
#[must_use]
pub const fn bit4_to_sc_logic_raw(bit: Bit4) -> u8 {
    match bit {
        Bit4::Zero => 0,
        Bit4::One => 1,
        Bit4::Z => 2,
        Bit4::X => 3,
    }
}

/// Decodes a SystemC `sc_dt::sc_logic_value_t` discriminant into `svrun::Bit4`.
#[must_use]
pub const fn sc_logic_raw_to_bit4(raw: u8) -> Bit4 {
    match raw {
        0 => Bit4::Zero,
        1 => Bit4::One,
        2 => Bit4::Z,
        _ => Bit4::X,
    }
}

/// Extracts an unsigned `u64` masked to `width` (`1..=64`) from planar value words.
#[must_use]
pub fn sv_words_to_u64(val_words: &[u32], width: u32) -> u64 {
    let w = width.clamp(1, 64);
    let lo = u64::from(val_words.first().copied().unwrap_or(0));
    let hi = u64::from(val_words.get(1).copied().unwrap_or(0));
    let raw = lo | (hi << 32);
    if w == 64 {
        raw
    } else {
        raw & ((1u64 << w) - 1)
    }
}

/// Encodes an unsigned `u64` masked to `width` into planar `u32` words.
#[must_use]
pub fn u64_to_sv_words(value: u64, width: u32) -> Vec<u32> {
    let w = width.max(1);
    let nwords = word_count(w);
    let mut out = vec![0u32; nwords];
    let masked = if w >= 64 {
        value
    } else {
        value & ((1u64 << w) - 1)
    };
    out[0] = masked as u32;
    if nwords > 1 {
        out[1] = (masked >> 32) as u32;
    }
    if let Some(last) = out.last_mut() {
        *last &= top_word_mask(w);
    }
    out
}

/// Extracts a sign-extended two's-complement `i64` from planar words of `width` (`1..=64`).
#[must_use]
pub fn sv_words_to_i64(val_words: &[u32], width: u32) -> i64 {
    let w = width.clamp(1, 64);
    let mut raw = sv_words_to_u64(val_words, w);
    if w < 64 {
        let sign_bit = 1u64 << (w - 1);
        if (raw & sign_bit) != 0 {
            let mask = (1u64 << w) - 1;
            raw |= !mask;
        }
    }
    raw as i64
}

/// Encodes a signed `i64` as masked two's-complement planar `u32` words of `width` (`1..=64`).
#[must_use]
pub fn i64_to_sv_words(value: i64, width: u32) -> Vec<u32> {
    let w = width.clamp(1, 64);
    u64_to_sv_words(value as u64, w)
}

/// Opaque session-checked handle to an attached SystemC `SC_MODULE`.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct ScModuleHandle {
    #[cfg(svrun_has_systemc)]
    session_id: u64,
    #[cfg(svrun_has_systemc)]
    idx: usize,
}

/// Opaque session-checked handle to a bound port entry inside [`SvrunScModuleBridge`].
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct BoundPortId {
    idx: usize,
}

#[cfg(svrun_has_systemc)]
#[derive(Clone, Debug)]
struct BoundPortEntry {
    session_id: u64,
    ffi_port_idx: usize,
    signal_id: Option<SignalId>,
    sv_path: String,
    sc_port: String,
    direction: BindingDirection,
    port_type: ScPortType,
}

/// Session-safe bridge managing an attached SystemC `SC_MODULE`, planar port bindings,
/// and SV→SC two-state [`XGuardLog`] events.
#[derive(Debug, Default)]
pub struct SvrunScModuleBridge {
    module: Option<ScModuleHandle>,
    #[cfg(svrun_has_systemc)]
    bindings: Vec<BoundPortEntry>,
    xguard_log: XGuardLog,
}

impl SvrunScModuleBridge {
    /// Creates an empty bridge without an attached SystemC module (suitable for standalone signals).
    #[must_use]
    pub fn new() -> Self {
        Self::default()
    }

    /// Creates a bridge and attaches a registered SystemC `SC_MODULE` (`type_name`).
    pub fn attach(rt: &mut ScRuntime, type_name: &str, instance_name: &str) -> ScResult<Self> {
        let mut bridge = Self::new();
        bridge.attach_module(rt, type_name, instance_name)?;
        Ok(bridge)
    }

    /// Attaches a registered compiled SystemC `SC_MODULE` to this bridge.
    pub fn attach_module(
        &mut self,
        rt: &mut ScRuntime,
        type_name: &str,
        instance_name: &str,
    ) -> ScResult<ScModuleHandle> {
        if self.module.is_some() {
            return Err(ScError::InvalidConfig(
                "SvrunScModuleBridge already has an attached SystemC module".to_string(),
            ));
        }
        #[cfg(svrun_has_systemc)]
        {
            let _ = rt;
            let (session_id, idx) = ffi::module_attach(type_name, instance_name)?;
            let handle = ScModuleHandle { session_id, idx };
            self.module = Some(handle);
            Ok(handle)
        }
        #[cfg(not(svrun_has_systemc))]
        {
            let _ = (rt, type_name, instance_name);
            Err(ScError::Unsupported(
                "SystemC 3.0 not installed".to_string(),
            ))
        }
    }

    /// Returns the number of auto-bound ports on the attached `SC_MODULE`.
    pub fn module_port_count(&self, rt: &ScRuntime) -> ScResult<u32> {
        let _ = rt;
        let Some(mod_handle) = self.module else {
            return Ok(0);
        };
        #[cfg(svrun_has_systemc)]
        {
            ffi::module_port_count(mod_handle.session_id, mod_handle.idx)
        }
        #[cfg(not(svrun_has_systemc))]
        {
            let _ = mod_handle;
            Err(ScError::Unsupported(
                "SystemC 3.0 not installed".to_string(),
            ))
        }
    }

    /// Binds a SystemVerilog signal from `design` to a SystemC port on the attached module.
    pub fn bind_port(
        &mut self,
        rt: &mut ScRuntime,
        design: &SimDesign,
        spec: PortBindingSpec,
    ) -> ScResult<BoundPortId> {
        self.bind_port_with_init(rt, design, None, spec)
    }

    /// Binds a SystemVerilog signal from `design` to a SystemC port, optionally pre-seeding
    /// `SvToSc` ports from `state` without firing `t=0` edge events or pre-`initial` X-guards.
    #[cfg_attr(not(svrun_has_systemc), allow(clippy::needless_pass_by_value))]
    pub fn bind_port_with_init(
        &mut self,
        rt: &mut ScRuntime,
        design: &SimDesign,
        state: Option<&StateBuffer>,
        spec: PortBindingSpec,
    ) -> ScResult<BoundPortId> {
        spec.port_type.validate()?;
        let sig_id = design.signal_by_path(&spec.sv_path).ok_or_else(|| {
            ScError::InvalidConfig(format!(
                "SystemVerilog signal `{}` not found in SimDesign",
                spec.sv_path
            ))
        })?;
        let decl = design.signal(sig_id).ok_or_else(|| {
            ScError::InvalidConfig(format!(
                "invalid SignalId {} for `{}`",
                sig_id.0, spec.sv_path
            ))
        })?;
        if decl.width != spec.port_type.width() {
            return Err(ScError::InvalidConfig(format!(
                "width mismatch binding SV `{}` ({} bits) to SC `{}` ({} bits)",
                spec.sv_path,
                decl.width,
                spec.sc_port,
                spec.port_type.width()
            )));
        }

        #[cfg(svrun_has_systemc)]
        {
            let _ = rt;
            let mod_handle = self.module.ok_or_else(|| {
                ScError::InvalidConfig("cannot bind module port before attach_module()".to_string())
            })?;
            let (ffi_port_idx, raw_kind, raw_width, raw_dir) =
                ffi::module_find_port(mod_handle.session_id, mod_handle.idx, &spec.sc_port)?;
            validate_found_port(
                &spec.sc_port,
                spec.port_type,
                spec.direction,
                raw_kind,
                raw_width,
                raw_dir,
            )?;

            if let Some(buf) = state {
                if spec.direction.allows_sv_to_sc() {
                    write_sv_signal_planar(
                        mod_handle.session_id,
                        ffi_port_idx,
                        buf,
                        sig_id,
                        &spec.sv_path,
                        &spec.sc_port,
                        spec.port_type,
                        0,
                        0,
                        true,
                        None,
                    )?;
                }
            }

            let idx = self.bindings.len();
            self.bindings.push(BoundPortEntry {
                session_id: mod_handle.session_id,
                ffi_port_idx,
                signal_id: Some(sig_id),
                sv_path: spec.sv_path,
                sc_port: spec.sc_port,
                direction: spec.direction,
                port_type: spec.port_type,
            });
            Ok(BoundPortId { idx })
        }
        #[cfg(not(svrun_has_systemc))]
        {
            let _ = (rt, state, sig_id);
            Err(ScError::Unsupported(
                "SystemC 3.0 not installed".to_string(),
            ))
        }
    }

    /// Binds a named port on the attached `SC_MODULE` without a `SimDesign` (for direct driving/reading).
    pub fn bind_sc_port(
        &mut self,
        rt: &mut ScRuntime,
        sc_port: &str,
        direction: BindingDirection,
        port_type: ScPortType,
    ) -> ScResult<BoundPortId> {
        port_type.validate()?;
        #[cfg(svrun_has_systemc)]
        {
            let _ = rt;
            let mod_handle = self.module.ok_or_else(|| {
                ScError::InvalidConfig("cannot bind module port before attach_module()".to_string())
            })?;
            let (ffi_port_idx, raw_kind, raw_width, raw_dir) =
                ffi::module_find_port(mod_handle.session_id, mod_handle.idx, sc_port)?;
            validate_found_port(sc_port, port_type, direction, raw_kind, raw_width, raw_dir)?;

            let idx = self.bindings.len();
            self.bindings.push(BoundPortEntry {
                session_id: mod_handle.session_id,
                ffi_port_idx,
                signal_id: None,
                sv_path: sc_port.to_string(),
                sc_port: sc_port.to_string(),
                direction,
                port_type,
            });
            Ok(BoundPortId { idx })
        }
        #[cfg(not(svrun_has_systemc))]
        {
            let _ = (rt, sc_port, direction);
            Err(ScError::Unsupported(
                "SystemC 3.0 not installed".to_string(),
            ))
        }
    }

    /// Creates a standalone SystemC `sc_signal` channel for direct planar round-trip testing.
    pub fn create_standalone_signal(
        &mut self,
        rt: &mut ScRuntime,
        name: &str,
        direction: BindingDirection,
        port_type: ScPortType,
    ) -> ScResult<BoundPortId> {
        port_type.validate()?;
        #[cfg(svrun_has_systemc)]
        {
            let _ = rt;
            let (session_id, ffi_port_idx) = ffi::port_create_standalone(
                name,
                port_type.to_raw_kind(),
                port_type.width(),
                direction.to_raw(),
            )?;
            let idx = self.bindings.len();
            self.bindings.push(BoundPortEntry {
                session_id,
                ffi_port_idx,
                signal_id: None,
                sv_path: name.to_string(),
                sc_port: name.to_string(),
                direction,
                port_type,
            });
            Ok(BoundPortId { idx })
        }
        #[cfg(not(svrun_has_systemc))]
        {
            let _ = (rt, name, direction);
            Err(ScError::Unsupported(
                "SystemC 3.0 not installed".to_string(),
            ))
        }
    }

    /// Pre-seeds all `SvToSc` / `InOut` bound ports from `state` before SystemC elaboration
    /// without firing spurious `t=0` edge events or pre-`initial` X-guard violations.
    pub fn init_sv_to_sc(&self, rt: &mut ScRuntime, state: &StateBuffer) -> ScResult<()> {
        #[cfg(svrun_has_systemc)]
        {
            let _ = rt;
            for entry in &self.bindings {
                if !entry.direction.allows_sv_to_sc() {
                    continue;
                }
                let Some(sig_id) = entry.signal_id else {
                    continue;
                };
                write_sv_signal_planar(
                    entry.session_id,
                    entry.ffi_port_idx,
                    state,
                    sig_id,
                    &entry.sv_path,
                    &entry.sc_port,
                    entry.port_type,
                    0,
                    0,
                    true,
                    None,
                )?;
            }
            Ok(())
        }
        #[cfg(not(svrun_has_systemc))]
        {
            let _ = (rt, state);
            Err(ScError::Unsupported(
                "SystemC 3.0 not installed".to_string(),
            ))
        }
    }

    /// Propagates all `SvToSc` / `InOut` signals from `state` to SystemC, enforcing
    /// two-state X-guards on `Bool`/`ScUint`/`ScInt`/`ScBv` ports.
    ///
    /// Returns `Ok(true)` if one or more X-guard violations occurred during this sync.
    pub fn sync_sv_to_sc(
        &mut self,
        rt: &mut ScRuntime,
        state: &StateBuffer,
        time: u64,
        delta: u64,
    ) -> ScResult<bool> {
        #[cfg(svrun_has_systemc)]
        {
            let _ = rt;
            let mut tripped = false;
            for entry in &self.bindings {
                if !entry.direction.allows_sv_to_sc() {
                    continue;
                }
                let Some(sig_id) = entry.signal_id else {
                    continue;
                };
                let violated = write_sv_signal_planar(
                    entry.session_id,
                    entry.ffi_port_idx,
                    state,
                    sig_id,
                    &entry.sv_path,
                    &entry.sc_port,
                    entry.port_type,
                    time,
                    delta,
                    false,
                    Some(&mut self.xguard_log),
                )?;
                tripped |= violated;
            }
            Ok(tripped)
        }
        #[cfg(not(svrun_has_systemc))]
        {
            let _ = (rt, state, time, delta);
            Err(ScError::Unsupported(
                "SystemC 3.0 not installed".to_string(),
            ))
        }
    }

    /// Reads all `ScToSv` (and optionally `InOut` when reading SystemC outputs) bound ports
    /// and appends `(SignalId, Logic4)` updates to `writes`.
    pub fn sync_sc_to_sv(
        &self,
        rt: &ScRuntime,
        writes: &mut Vec<(SignalId, Logic4)>,
    ) -> ScResult<()> {
        #[cfg(svrun_has_systemc)]
        {
            let _ = rt;
            for entry in &self.bindings {
                if !entry.direction.allows_sc_to_sv() {
                    continue;
                }
                let Some(sig_id) = entry.signal_id else {
                    continue;
                };
                let val = read_port_entry_logic4(entry)?;
                writes.push((sig_id, val));
            }
            Ok(())
        }
        #[cfg(not(svrun_has_systemc))]
        {
            let _ = (rt, writes);
            Err(ScError::Unsupported(
                "SystemC 3.0 not installed".to_string(),
            ))
        }
    }

    /// Writes a [`Logic4`] value directly to a bound port (enforcing X-guard if two-state
    /// and `!init_no_event`). Returns `Ok(true)` if an X-guard violation was recorded.
    pub fn write_port_logic4(
        &mut self,
        rt: &mut ScRuntime,
        id: BoundPortId,
        val: &Logic4,
        time: u64,
        delta: u64,
        init_no_event: bool,
    ) -> ScResult<bool> {
        #[cfg(svrun_has_systemc)]
        {
            let _ = rt;
            let entry = self
                .bindings
                .get(id.idx)
                .ok_or_else(|| ScError::InvalidConfig(format!("invalid BoundPortId {}", id.idx)))?;
            let width = entry.port_type.width();
            if val.width() != width {
                return Err(ScError::InvalidConfig(format!(
                    "width mismatch writing {} bits to SC `{}` ({} bits)",
                    val.width(),
                    entry.sc_port,
                    width
                )));
            }
            let nwords = entry.port_type.word_len();
            let top_mask = top_word_mask(width);

            let mut v_words = val.val_words().to_vec();
            let mut x_words = val.xz_words().to_vec();
            v_words.resize(nwords, 0);
            x_words.resize(nwords, 0);
            if let Some(last) = v_words.last_mut() {
                *last &= top_mask;
            }
            if let Some(last) = x_words.last_mut() {
                *last &= top_mask;
            }

            let mut tripped = false;
            if entry.port_type.is_two_state() {
                if let Some(summary) = xguard::inspect_planar_words(
                    &v_words,
                    &x_words,
                    width,
                    xguard::DEFAULT_MAX_XZ_BITS,
                ) {
                    let raw = Logic4::from_planes(
                        width,
                        entry.port_type.is_signed(),
                        v_words.clone(),
                        x_words.clone(),
                    );
                    xguard::coerce_planar_words_in_place(&mut v_words, &mut x_words, width);
                    if !init_no_event {
                        let coerced = Logic4::from_planes(
                            width,
                            entry.port_type.is_signed(),
                            v_words.clone(),
                            x_words.clone(),
                        );
                        self.xguard_log.record(XGuardEvent {
                            time,
                            delta,
                            signal_path: entry.sv_path.clone(),
                            sc_port: entry.sc_port.clone(),
                            port_type: Some(entry.port_type),
                            value: raw,
                            coerced_value: coerced,
                            has_x: summary.has_x,
                            has_z: summary.has_z,
                            xz_bit_count: summary.xz_bit_count,
                            xz_bits: summary.xz_bits,
                        });
                        tripped = true;
                    }
                }
            }

            ffi::port_write_planar(
                entry.session_id,
                entry.ffi_port_idx,
                &v_words,
                &x_words,
                init_no_event,
            )?;
            Ok(tripped)
        }
        #[cfg(not(svrun_has_systemc))]
        {
            let _ = (rt, id, val, time, delta, init_no_event);
            Err(ScError::Unsupported(
                "SystemC 3.0 not installed".to_string(),
            ))
        }
    }

    /// Reads the current value of a bound SystemC port as a [`Logic4`].
    pub fn read_port_logic4(&self, rt: &ScRuntime, id: BoundPortId) -> ScResult<Logic4> {
        #[cfg(svrun_has_systemc)]
        {
            let _ = rt;
            let entry = self
                .bindings
                .get(id.idx)
                .ok_or_else(|| ScError::InvalidConfig(format!("invalid BoundPortId {}", id.idx)))?;
            read_port_entry_logic4(entry)
        }
        #[cfg(not(svrun_has_systemc))]
        {
            let _ = (rt, id);
            Err(ScError::Unsupported(
                "SystemC 3.0 not installed".to_string(),
            ))
        }
    }

    /// Returns all captured SV→SC 2-state X-guard violation events.
    #[must_use]
    pub fn x_guard_events(&self) -> &[XGuardEvent] {
        self.xguard_log.events()
    }

    /// Drains and returns all captured X-guard violation events.
    pub fn drain_x_guard_events(&mut self) -> Vec<XGuardEvent> {
        self.xguard_log.drain()
    }

    /// Clears all captured X-guard violation events.
    pub fn clear_x_guard_events(&mut self) {
        self.xguard_log.clear();
    }

    /// Returns a reference to the internal [`XGuardLog`].
    #[must_use]
    pub fn x_guard_log(&self) -> &XGuardLog {
        &self.xguard_log
    }

    /// Returns a mutable reference to the internal [`XGuardLog`].
    pub fn x_guard_log_mut(&mut self) -> &mut XGuardLog {
        &mut self.xguard_log
    }
}

#[cfg(svrun_has_systemc)]
fn validate_found_port(
    sc_port: &str,
    expected_type: ScPortType,
    expected_dir: BindingDirection,
    raw_kind: i32,
    raw_width: u32,
    raw_dir: i32,
) -> ScResult<()> {
    let found_type = ScPortType::from_raw(raw_kind, raw_width).ok_or_else(|| {
        ScError::Runtime(format!(
            "unknown SystemC port kind {raw_kind} on `{sc_port}`"
        ))
    })?;
    if found_type != expected_type {
        return Err(ScError::InvalidConfig(format!(
            "SystemC port `{sc_port}` has type {found_type:?}, expected {expected_type:?}"
        )));
    }
    let found_dir = BindingDirection::from_raw(raw_dir).ok_or_else(|| {
        ScError::Runtime(format!(
            "unknown SystemC port direction {raw_dir} on `{sc_port}`"
        ))
    })?;
    let dir_ok = match expected_dir {
        BindingDirection::SvToSc => matches!(
            found_dir,
            BindingDirection::SvToSc | BindingDirection::InOut
        ),
        BindingDirection::ScToSv => matches!(
            found_dir,
            BindingDirection::ScToSv | BindingDirection::InOut
        ),
        BindingDirection::InOut => matches!(found_dir, BindingDirection::InOut),
    };
    if !dir_ok {
        return Err(ScError::InvalidConfig(format!(
            "SystemC port `{sc_port}` direction {found_dir:?} is incompatible with {expected_dir:?}"
        )));
    }
    Ok(())
}

#[cfg(svrun_has_systemc)]
#[allow(clippy::too_many_arguments)]
fn write_sv_signal_planar(
    session_id: u64,
    ffi_port_idx: usize,
    state: &StateBuffer,
    sig_id: SignalId,
    sv_path: &str,
    sc_port: &str,
    port_type: ScPortType,
    time: u64,
    delta: u64,
    init_no_event: bool,
    xguard_log: Option<&mut XGuardLog>,
) -> ScResult<bool> {
    let mut val_words = Vec::new();
    let mut xz_words = Vec::new();
    let enforce_two_state = port_type.is_two_state();
    let (violated, event) = xguard::read_and_guard_signal(
        state,
        sig_id,
        sv_path,
        sc_port,
        Some(port_type),
        time,
        delta,
        enforce_two_state,
        &mut val_words,
        &mut xz_words,
    )?;
    if let (Some(log), Some(ev)) = (xguard_log, event) {
        log.record(ev);
    }
    ffi::port_write_planar(
        session_id,
        ffi_port_idx,
        &val_words,
        &xz_words,
        init_no_event,
    )?;
    Ok(violated && !init_no_event)
}

#[cfg(svrun_has_systemc)]
fn read_port_entry_logic4(entry: &BoundPortEntry) -> ScResult<Logic4> {
    let width = entry.port_type.width();
    let nwords = entry.port_type.word_len();
    let mut val_words = vec![0u32; nwords];
    let mut xz_words = vec![0u32; nwords];
    ffi::port_read_planar(
        entry.session_id,
        entry.ffi_port_idx,
        &mut val_words,
        &mut xz_words,
    )?;
    Ok(Logic4::from_planes(
        width,
        entry.port_type.is_signed(),
        val_words,
        xz_words,
    ))
}
