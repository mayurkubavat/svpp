//! Core `WaveDb` waveform model, live ingestion APIs, and attribution metadata.

use std::collections::{BTreeMap, BTreeSet};

use crate::error::{WaveDbError, WaveDbResult};
use crate::value::{word_count, WaveValue};

/// Maximum supported bit width for a single waveform signal (`16,777,216` bits = 16 Mbit).
pub const MAX_SIGNAL_WIDTH: u32 = 16_777_216;

/// Maximum cumulative initial-state buffer bytes allowed while loading a waveform (`256 MiB`).
pub const MAX_TOTAL_INIT_BYTES: u64 = 256 * 1024 * 1024;

/// Maximum cumulative sample storage bytes allowed by default (`256 MiB`).
pub const MAX_TOTAL_SAMPLE_BYTES: u64 = 256 * 1024 * 1024;

/// Maximum cumulative attribution metadata bytes allowed by default (`256 MiB`).
pub const MAX_TOTAL_ATTRIBUTION_BYTES: u64 = 256 * 1024 * 1024;

/// Configurable memory and signal-width budgets for [`WaveDb`] ingestion.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct WaveDbLimits {
    /// Maximum allowed bit width for a single signal (default: [`MAX_SIGNAL_WIDTH`]).
    pub max_signal_width: u32,
    /// Maximum cumulative initial-state / signal-metadata bytes (default: [`MAX_TOTAL_INIT_BYTES`]).
    pub max_init_bytes: u64,
    /// Maximum cumulative sample storage bytes (default: [`MAX_TOTAL_SAMPLE_BYTES`]).
    pub max_sample_bytes: u64,
    /// Maximum cumulative driver-attribution bytes (default: [`MAX_TOTAL_ATTRIBUTION_BYTES`]).
    pub max_attribution_bytes: u64,
}

impl Default for WaveDbLimits {
    fn default() -> Self {
        Self {
            max_signal_width: MAX_SIGNAL_WIDTH,
            max_init_bytes: MAX_TOTAL_INIT_BYTES,
            max_sample_bytes: MAX_TOTAL_SAMPLE_BYTES,
            max_attribution_bytes: MAX_TOTAL_ATTRIBUTION_BYTES,
        }
    }
}

/// Returns the planar `(val_words + xz_words)` byte footprint for a `width`-bit [`WaveValue`].
#[must_use]
pub const fn init_bytes_for(width: u32) -> u64 {
    (word_count(width) as u64) * 8
}

/// Estimates the allocator-aware inline and heap byte footprint for a single [`WaveSample`].
#[must_use]
pub const fn sample_bytes_for(width: u32, string_len: usize) -> u64 {
    let init_bytes = init_bytes_for(width);
    let words_heap = if init_bytes < 32 { 32 } else { init_bytes };
    let str_heap = if string_len == 0 {
        0
    } else if string_len < 16 {
        16
    } else {
        string_len as u64
    };
    (std::mem::size_of::<WaveSample>() as u64)
        .saturating_add(words_heap)
        .saturating_add(str_heap)
}

/// Estimates the allocator-aware inline and heap byte footprint for a [`WaveSignalMeta`].
#[must_use]
pub const fn signal_meta_bytes_for(width: u32, path_len: usize) -> u64 {
    let init_bytes = init_bytes_for(width);
    let words_heap = if init_bytes < 32 { 32 } else { init_bytes };
    (std::mem::size_of::<WaveSignalMeta>() as u64)
        .saturating_add(words_heap)
        .saturating_add((path_len as u64).saturating_mul(2))
        .saturating_add(128)
}

const fn signal_overhead_bytes_for(path_len: usize) -> u64 {
    (std::mem::size_of::<WaveSignalMeta>() as u64)
        .saturating_add(32)
        .saturating_add((path_len as u64).saturating_mul(2))
        .saturating_add(128)
}

fn attribution_bytes_for(attr: &DriverAttribution) -> u64 {
    let branches_bytes =
        (attr.branches.len() as u64).saturating_mul(std::mem::size_of::<BranchOutcome>() as u64);
    let mut branch_str_bytes = 0u64;
    for b in &attr.branches {
        branch_str_bytes = branch_str_bytes
            .saturating_add(b.condition.len() as u64)
            .saturating_add(b.evaluated.len() as u64);
    }
    let reads_bytes = (attr.reads.len() as u64).saturating_mul(4);
    (std::mem::size_of::<DriverAttribution>() as u64)
        .saturating_add(attr.process.len() as u64)
        .saturating_add(branches_bytes)
        .saturating_add(branch_str_bytes)
        .saturating_add(reads_bytes)
}

/// Dense 0-based signal identifier inside a [`WaveDb`].
#[derive(Clone, Copy, Debug, PartialEq, Eq, PartialOrd, Ord, Hash)]
pub struct WaveSignalId(pub u32);

/// Source location preserved from `svlang` via `svrun::ir::SourceLoc`.
///
/// `file == 0` represents [`SourceLoc::UNKNOWN`]. Real file IDs are 1-based indices
/// returned by [`WaveDb::add_file`].
#[derive(Clone, Copy, Debug, PartialEq, Eq, Hash, Default)]
pub struct SourceLoc {
    /// 1-based file index (`0` = unknown).
    pub file: u32,
    /// 1-based line number (`0` = unknown).
    pub line: u32,
    /// 1-based column number (`0` = unspecified).
    pub column: u32,
    /// Optional macro expansion `(file, line)` origin.
    pub expansion: Option<(u32, u32)>,
}

impl SourceLoc {
    /// Sentinel unknown location.
    pub const UNKNOWN: Self = Self {
        file: 0,
        line: 0,
        column: 0,
        expansion: None,
    };

    /// Returns `true` when both `file` and `line` are non-zero.
    #[must_use]
    pub const fn is_known(self) -> bool {
        self.file != 0 && self.line != 0
    }
}

/// Branch construct kind matching `svrun::ir::BranchKind`.
#[derive(Clone, Copy, Debug, PartialEq, Eq, Hash)]
pub enum BranchKind {
    /// Procedural `if` / `else if` branch.
    If,
    /// Procedural `case` / `casez` / `casex` arm.
    Case,
    /// Continuous or expression ternary `cond ? a : b`.
    Ternary,
}

impl BranchKind {
    /// Lowercase machine-readable representation for Evidence Packet JSON.
    #[must_use]
    pub const fn as_str(self) -> &'static str {
        match self {
            Self::If => "if",
            Self::Case => "case",
            Self::Ternary => "ternary",
        }
    }
}

/// Evaluated branch predicate outcome matching `svrun::trace::BranchDecision`.
#[derive(Clone, Debug, PartialEq, Eq)]
pub struct BranchOutcome {
    /// Source location of the branch condition.
    pub loc: SourceLoc,
    /// Construct kind (`if`, `case`, `ternary`).
    pub kind: BranchKind,
    /// Source predicate expression text.
    pub condition: String,
    /// Formatted evaluated condition value at the point of write.
    pub evaluated: String,
    /// Whether this branch arm was taken.
    pub taken: bool,
}

/// Classification of how an unknown (`X` / `Z`) state originated.
#[derive(Clone, Copy, Debug, PartialEq, Eq, Hash)]
pub enum XInjectionKind {
    /// Variable or register started uninitialized at `t=0`.
    Uninit,
    /// High-impedance (`Z`) net with no active driver.
    UndrivenZ,
    /// Multiple conflicting drivers on a net produced `X`.
    TristateContention,
    /// Out-of-bounds or `X`-valued index selection produced `X`.
    XIndex,
    /// Literal `'x` / `'bx` assigned directly under the active branch.
    ExplicitXLiteral,
    /// Arithmetic, shift, or division by zero/unknown produced `X`.
    ArithmeticOrShiftX,
    /// Procedural `force` injected `X`/`Z`.
    ForceX,
    /// Unknown value propagated from an upstream read signal.
    UpstreamX,
    /// Origin cannot be narrowed further (e.g. raw VCD/FST without driver attribution).
    UnknownOrigin,
}

impl XInjectionKind {
    /// Lowercase machine-readable identifier for Evidence Packet JSON.
    #[must_use]
    pub const fn as_str(self) -> &'static str {
        match self {
            Self::Uninit => "uninit",
            Self::UndrivenZ => "undriven_z",
            Self::TristateContention => "tristate_contention",
            Self::XIndex => "x_index",
            Self::ExplicitXLiteral => "explicit_x_literal",
            Self::ArithmeticOrShiftX => "arithmetic_or_shift_x",
            Self::ForceX => "force_x",
            Self::UpstreamX => "upstream_x",
            Self::UnknownOrigin => "unknown_origin",
        }
    }

    /// Returns `true` if this kind represents a local root injection rather than propagation.
    #[must_use]
    pub const fn is_local_root(self) -> bool {
        !matches!(self, Self::UpstreamX)
    }
}

/// Dynamic write attribution matching `svrun::trace::WriteAttribution`.
#[derive(Clone, Debug, PartialEq, Eq)]
pub struct DriverAttribution {
    /// Simulation timestamp of the attributed write.
    pub time: u64,
    /// Zero-based delta cycle index at `time`.
    pub delta: u32,
    /// Target signal written by this event.
    pub signal: WaveSignalId,
    /// Name of the driving process or continuous assignment.
    pub process: String,
    /// Optional statement ID from `svrun::ir::StmtId`.
    pub stmt_id: Option<u32>,
    /// Optional source location of the driving assignment.
    pub loc: Option<SourceLoc>,
    /// Evaluated branch predicates active along the execution path to this write.
    pub branches: Vec<BranchOutcome>,
    /// Upstream signals read when computing the assigned value.
    pub reads: Vec<WaveSignalId>,
    /// Optional explicit X-injection classification from the simulator.
    pub x_injection: Option<XInjectionKind>,
}

/// Static driver fallback edge used when dynamic attribution is absent (e.g. VCD/FST + IR).
#[derive(Clone, Debug, PartialEq, Eq)]
pub struct StaticDriver {
    /// Driving process or continuous assignment name.
    pub process: String,
    /// Optional source location of the driver statement.
    pub loc: Option<SourceLoc>,
    /// Upstream signals referenced in the RHS/sensitivity of this driver.
    pub reads: Vec<WaveSignalId>,
    /// Optional static branch/condition summary.
    pub condition_hint: Option<String>,
}

/// Single signal difference inside a [`WhatIfSummary`].
#[derive(Clone, Debug, PartialEq, Eq)]
pub struct WhatIfSignalDiff {
    /// Hierarchical signal path.
    pub path: String,
    /// Baseline formatted value before counterfactual intervention.
    pub before: String,
    /// Counterfactual formatted value after intervention.
    pub after: String,
    /// Whether the counterfactual value contains `X`.
    pub has_x: bool,
    /// Whether the counterfactual value contains `Z`.
    pub has_z: bool,
}

/// Compact counterfactual `what_if` attachment adapted from `svrun::query::WhatIfReport`.
#[derive(Clone, Debug, PartialEq, Eq)]
pub struct WhatIfSummary {
    /// Must remain `true` for counterfactual/forced runs to enforce AI truthfulness.
    pub under_ai: bool,
    /// Counterfactual window start timestamp.
    pub start_time: u64,
    /// Counterfactual window end timestamp.
    pub end_time: u64,
    /// Stop reason for the counterfactual run.
    pub stop_reason: String,
    /// Delta in simulator stdout relative to baseline.
    pub stdout_delta: String,
    /// Signals whose settled values diverged under the counterfactual run.
    pub changed_signals: Vec<WhatIfSignalDiff>,
}

/// Underlying waveform variable storage kind.
#[derive(Clone, Copy, Debug, PartialEq, Eq, Hash)]
pub enum WaveVarKind {
    /// Standard 2-state or 4-state bit vector (`logic`, `reg`, `wire`, `bit`, `int`).
    Logic,
    /// IEEE-754 64-bit floating-point (`real`, `realtime`, `shortreal`).
    Real,
    /// Variable-length UTF-8 string (`string`).
    String,
    /// Named event (`event`).
    Event,
}

impl WaveVarKind {
    /// Machine-readable label for Evidence Packet payloads.
    #[must_use]
    pub const fn as_str(self) -> &'static str {
        match self {
            Self::Logic => "logic",
            Self::Real => "real",
            Self::String => "string",
            Self::Event => "event",
        }
    }
}

/// Input specification for registering a signal via [`WaveDb::add_signal`].
#[derive(Clone, Debug, PartialEq, Eq)]
pub struct WaveSignalSpec {
    /// Full hierarchical dot-separated path (e.g. `top.u_dut.q`).
    pub full_path: String,
    /// Signal bit width (forced to `64` for `Real`, minimum `1`).
    pub width: u32,
    /// Whether the signal uses signed arithmetic/formatting.
    pub signed: bool,
    /// Whether the signal supports 4-state (`X`/`Z`) values.
    pub four_state: bool,
    /// Whether the signal is a net (`wire`/`tri`) vs variable (`logic`/`reg`).
    pub is_net: bool,
    /// Variable kind (`Logic`, `Real`, `String`, `Event`).
    pub kind: WaveVarKind,
    /// Optional declaration source location.
    pub decl_loc: Option<SourceLoc>,
    /// Initial value before timestamp `0` or first sample.
    pub init: WaveValue,
}

impl WaveSignalSpec {
    /// Creates a 4-state unsigned [`WaveVarKind::Logic`] signal spec initialized to `X`.
    #[must_use]
    pub fn new(full_path: impl Into<String>, width: u32) -> Self {
        let w = width.max(1);
        Self {
            full_path: full_path.into(),
            width,
            signed: false,
            four_state: true,
            is_net: false,
            kind: WaveVarKind::Logic,
            decl_loc: None,
            init: WaveValue::all_x(w, false),
        }
    }

    /// Sets signedness.
    #[must_use]
    pub const fn with_signed(mut self, signed: bool) -> Self {
        self.signed = signed;
        self
    }

    /// Sets 4-state vs 2-state semantics.
    #[must_use]
    pub const fn with_four_state(mut self, four_state: bool) -> Self {
        self.four_state = four_state;
        self
    }

    /// Marks the signal as a net (`wire`/`tri`) or variable.
    #[must_use]
    pub const fn with_is_net(mut self, is_net: bool) -> Self {
        self.is_net = is_net;
        self
    }

    /// Sets the variable kind (`Logic`, `Real`, `String`, `Event`).
    #[must_use]
    pub const fn with_kind(mut self, kind: WaveVarKind) -> Self {
        self.kind = kind;
        self
    }

    /// Attaches a declaration [`SourceLoc`].
    #[must_use]
    pub const fn with_decl_loc(mut self, loc: Option<SourceLoc>) -> Self {
        self.decl_loc = loc;
        self
    }

    /// Overrides the initial value before the first recorded sample.
    #[must_use]
    pub fn with_init(mut self, init: WaveValue) -> Self {
        self.init = init;
        self
    }
}

/// Stored metadata for a signal registered in [`WaveDb`].
#[derive(Clone, Debug, PartialEq, Eq)]
pub struct WaveSignalMeta {
    /// Dense 0-based signal identifier.
    pub id: WaveSignalId,
    /// Full hierarchical dot-separated path.
    pub full_path: String,
    /// Parent scope path (empty for top-level signals).
    pub scope: String,
    /// Leaf signal name.
    pub name: String,
    /// Bit width (minimum `1`).
    pub width: u32,
    /// Signedness flag.
    pub signed: bool,
    /// 4-state (`true`) vs 2-state (`false`) flag.
    pub four_state: bool,
    /// Net (`wire`/`tri`) vs variable (`logic`/`reg`) flag.
    pub is_net: bool,
    /// Storage kind (`Logic`, `Real`, `String`, `Event`).
    pub kind: WaveVarKind,
    /// Optional declaration location.
    pub decl_loc: Option<SourceLoc>,
    /// Initial value at simulation start.
    pub init: WaveValue,
}

/// Single timestamped waveform value change.
#[derive(Clone, Debug, PartialEq, Eq)]
pub struct WaveSample {
    /// Simulation timestamp.
    pub time: u64,
    /// Zero-based delta cycle within `time`.
    pub delta: u32,
    /// Planar 4-state value (or IEEE-754 bits for [`WaveVarKind::Real`]).
    pub value: WaveValue,
    /// Optional UTF-8 string payload for [`WaveVarKind::String`] signals.
    pub string_value: Option<String>,
}

enum SampleSlot {
    Push,
    OverwriteTail,
    OverwriteAt(usize),
    InsertAt(usize),
}

/// Deterministic planar 4-state waveform database supporting VCD, FST, and live simulation runs.
#[derive(Clone, Debug)]
pub struct WaveDb {
    files: Vec<String>,
    timescale_exponent: i8,
    end_time: u64,
    default_max_tokens: usize,
    limits: WaveDbLimits,
    total_init_bytes: u64,
    total_meta_bytes: u64,
    total_sample_bytes: u64,
    total_attribution_bytes: u64,
    version: String,
    date: String,
    signals: Vec<WaveSignalMeta>,
    by_path: BTreeMap<String, WaveSignalId>,
    aliases: BTreeMap<String, WaveSignalId>,
    ambiguous_aliases: BTreeSet<String>,
    samples: Vec<Vec<WaveSample>>,
    attributions: Vec<Vec<DriverAttribution>>,
    static_drivers: Vec<Vec<StaticDriver>>,
}

impl Default for WaveDb {
    fn default() -> Self {
        Self::new()
    }
}

impl WaveDb {
    /// Default Evidence Packet token budget (`1800`, keeping payloads within `~500–2,000` tokens).
    pub const DEFAULT_MAX_TOKENS: usize = 1800;

    /// Creates an empty [`WaveDb`] with default `1ns` timescale (`-9`) and `1800` token budget.
    #[must_use]
    pub fn new() -> Self {
        Self {
            files: Vec::new(),
            timescale_exponent: -9,
            end_time: 0,
            default_max_tokens: Self::DEFAULT_MAX_TOKENS,
            limits: WaveDbLimits::default(),
            total_init_bytes: 0,
            total_meta_bytes: 0,
            total_sample_bytes: 0,
            total_attribution_bytes: 0,
            version: String::new(),
            date: String::new(),
            signals: Vec::new(),
            by_path: BTreeMap::new(),
            aliases: BTreeMap::new(),
            ambiguous_aliases: BTreeSet::new(),
            samples: Vec::new(),
            attributions: Vec::new(),
            static_drivers: Vec::new(),
        }
    }

    /// Configures the memory and signal-width limits enforced by this [`WaveDb`].
    #[must_use]
    pub const fn with_limits(mut self, limits: WaveDbLimits) -> Self {
        self.limits = limits;
        self
    }

    /// Returns the active memory and signal-width limits for this [`WaveDb`].
    #[must_use]
    pub const fn limits(&self) -> WaveDbLimits {
        self.limits
    }

    /// Updates the active memory and signal-width limits for this [`WaveDb`].
    pub fn set_limits(&mut self, limits: WaveDbLimits) {
        self.limits = limits;
    }

    /// Configures the cumulative sample byte budget for this [`WaveDb`].
    #[must_use]
    pub const fn with_max_sample_bytes(mut self, max_sample_bytes: u64) -> Self {
        self.limits.max_sample_bytes = max_sample_bytes;
        self
    }

    /// Returns the cumulative sample byte budget for this [`WaveDb`].
    #[must_use]
    pub const fn max_sample_bytes(&self) -> u64 {
        self.limits.max_sample_bytes
    }

    /// Updates the cumulative sample byte budget for this [`WaveDb`].
    pub fn set_max_sample_bytes(&mut self, max_sample_bytes: u64) {
        self.limits.max_sample_bytes = max_sample_bytes;
    }

    /// Returns the current tracked cumulative sample storage bytes.
    #[must_use]
    pub const fn total_sample_bytes(&self) -> u64 {
        self.total_sample_bytes
    }

    /// Returns the current tracked cumulative initial-state buffer bytes.
    #[must_use]
    pub const fn total_init_bytes(&self) -> u64 {
        self.total_init_bytes
    }

    /// Returns the current tracked cumulative attribution metadata bytes.
    #[must_use]
    pub const fn total_attribution_bytes(&self) -> u64 {
        self.total_attribution_bytes
    }

    /// Configures the default `max_tokens` budget used by Evidence Packet seams.
    #[must_use]
    pub fn with_max_tokens(mut self, max_tokens: usize) -> Self {
        self.default_max_tokens = max_tokens.max(128);
        self
    }

    /// Returns the default `max_tokens` budget for Evidence Packet generation.
    #[must_use]
    pub const fn max_tokens(&self) -> usize {
        self.default_max_tokens
    }

    /// Updates the default `max_tokens` budget.
    pub fn set_max_tokens(&mut self, max_tokens: usize) {
        self.default_max_tokens = max_tokens.max(128);
    }

    /// Returns the base-10 timescale exponent (e.g. `-9` for `1ns`).
    #[must_use]
    pub const fn timescale_exponent(&self) -> i8 {
        self.timescale_exponent
    }

    /// Sets the base-10 timescale exponent (e.g. `-9` for `1ns`, `-12` for `1ps`).
    pub fn set_timescale_exponent(&mut self, exp: i8) {
        self.timescale_exponent = exp;
    }

    /// Returns the maximum observed or declared simulation timestamp.
    #[must_use]
    pub const fn end_time(&self) -> u64 {
        self.end_time
    }

    /// Updates the maximum simulation timestamp if `end_time` is larger.
    pub fn set_end_time(&mut self, end_time: u64) {
        self.end_time = self.end_time.max(end_time);
    }

    /// Returns the waveform producer version string, if present.
    #[must_use]
    pub fn version(&self) -> &str {
        &self.version
    }

    /// Sets the waveform producer version string.
    pub fn set_version(&mut self, version: impl Into<String>) {
        self.version = version.into();
    }

    /// Returns the waveform creation date string, if present.
    #[must_use]
    pub fn date(&self) -> &str {
        &self.date
    }

    /// Sets the waveform creation date string.
    pub fn set_date(&mut self, date: impl Into<String>) {
        self.date = date.into();
    }

    /// Registers a source file path and returns its 1-based file ID (`0` is reserved for
    /// [`SourceLoc::UNKNOWN`]). Deduplicates identical paths deterministically.
    pub fn add_file(&mut self, path: impl Into<String>) -> u32 {
        let p = path.into();
        if p.is_empty() {
            return 0;
        }
        if let Some(pos) = self.files.iter().position(|existing| existing == &p) {
            return (pos + 1) as u32;
        }
        self.files.push(p);
        self.files.len() as u32
    }

    /// Populates the file table from an external vector whose slot `0` may hold an unknown
    /// sentinel (`""` or `"<unknown>"`), preserving 1-based [`SourceLoc::file`] indexing.
    pub fn set_files_with_unknown_slot(&mut self, files: Vec<String>) {
        self.files.clear();
        let start = usize::from(
            files
                .first()
                .is_some_and(|s| s.is_empty() || s == "<unknown>"),
        );
        for f in files.into_iter().skip(start) {
            self.files.push(f);
        }
    }

    /// Returns the registered source file paths (index `0` corresponds to `SourceLoc::file == 1`).
    #[must_use]
    pub fn files(&self) -> &[String] {
        &self.files
    }

    /// Formats a [`SourceLoc`] as `"<file>:<line>"` when known, or `None` when unknown/invalid.
    #[must_use]
    pub fn resolve_loc(&self, loc: SourceLoc) -> Option<String> {
        if !loc.is_known() {
            return None;
        }
        let idx = (loc.file - 1) as usize;
        let file = self.files.get(idx)?;
        Some(format!("{file}:{}", loc.line))
    }

    pub(crate) fn ensure_signal_budget(&self, full_path: &str, width: u32) -> WaveDbResult<()> {
        if self.by_path.contains_key(full_path) {
            return Ok(());
        }
        let new_init = self.total_init_bytes.saturating_add(init_bytes_for(width));
        if new_init > self.limits.max_init_bytes {
            return Err(WaveDbError::MemoryBudgetExceeded {
                limit_bytes: self.limits.max_init_bytes,
                requested_bytes: new_init,
                message: format!(
                    "signal initial-state allocation exceeds {} bytes",
                    self.limits.max_init_bytes
                ),
            });
        }
        let new_meta = self
            .total_meta_bytes
            .saturating_add(signal_overhead_bytes_for(full_path.len()));
        if new_meta > self.limits.max_init_bytes {
            return Err(WaveDbError::MemoryBudgetExceeded {
                limit_bytes: self.limits.max_init_bytes,
                requested_bytes: new_meta,
                message: format!(
                    "signal metadata allocation exceeds {} bytes",
                    self.limits.max_init_bytes
                ),
            });
        }
        Ok(())
    }

    /// Registers a signal in the database (idempotent if `full_path` already exists with
    /// matching width).
    pub fn add_signal(&mut self, spec: WaveSignalSpec) -> WaveDbResult<WaveSignalId> {
        if spec.width == 0
            && !matches!(
                spec.kind,
                WaveVarKind::Real | WaveVarKind::String | WaveVarKind::Event
            )
        {
            return Err(WaveDbError::InvalidWidth {
                width: 0,
                message: format!("signal '{}' must have width >= 1", spec.full_path),
            });
        }
        let eff_width = match spec.kind {
            WaveVarKind::Real => 64,
            WaveVarKind::String | WaveVarKind::Event => spec.width.max(1),
            WaveVarKind::Logic => spec.width,
        };
        if eff_width > self.limits.max_signal_width {
            return Err(WaveDbError::InvalidWidth {
                width: eff_width,
                message: format!(
                    "signal '{}' width {} exceeds maximum supported width {}",
                    spec.full_path, eff_width, self.limits.max_signal_width
                ),
            });
        }

        if let Some(&existing_id) = self.by_path.get(&spec.full_path) {
            let meta = &mut self.signals[existing_id.0 as usize];
            if meta.width != eff_width {
                return Err(WaveDbError::InvalidWidth {
                    width: eff_width,
                    message: format!(
                        "signal '{}' already registered with width {}",
                        spec.full_path, meta.width
                    ),
                });
            }
            if spec.decl_loc.is_some() {
                meta.decl_loc = spec.decl_loc;
            }
            return Ok(existing_id);
        }

        self.ensure_signal_budget(&spec.full_path, eff_width)?;

        let (scope, name) = match spec.full_path.rsplit_once('.') {
            Some((s, n)) => (s.to_string(), n.to_string()),
            None => (String::new(), spec.full_path.clone()),
        };

        let mut init = spec.init.resize(eff_width, spec.signed);
        if !spec.four_state {
            init = init.to_two_state();
        }

        let init_bytes = init_bytes_for(eff_width);
        let meta_bytes = signal_overhead_bytes_for(spec.full_path.len());
        let id = WaveSignalId(self.signals.len() as u32);
        let meta = WaveSignalMeta {
            id,
            full_path: spec.full_path.clone(),
            scope,
            name,
            width: eff_width,
            signed: spec.signed,
            four_state: spec.four_state,
            is_net: spec.is_net,
            kind: spec.kind,
            decl_loc: spec.decl_loc,
            init,
        };
        self.aliases.remove(&spec.full_path);
        self.by_path.insert(spec.full_path, id);
        self.signals.push(meta);
        self.samples.push(Vec::new());
        self.attributions.push(Vec::new());
        self.static_drivers.push(Vec::new());
        self.total_init_bytes = self.total_init_bytes.saturating_add(init_bytes);
        self.total_meta_bytes = self.total_meta_bytes.saturating_add(meta_bytes);
        Ok(id)
    }

    /// Registers an unambiguous lookup alias (for example `top.bus` when declared as `top.bus[7:0]`).
    pub fn register_lookup_alias(&mut self, alias: impl Into<String>, id: WaveSignalId) {
        let alias_str = alias.into();
        if self.by_path.contains_key(&alias_str) || self.ambiguous_aliases.contains(&alias_str) {
            return;
        }
        if let Some(&existing) = self.aliases.get(&alias_str) {
            if existing != id {
                self.aliases.remove(&alias_str);
                self.ambiguous_aliases.insert(alias_str);
            }
        } else {
            self.aliases.insert(alias_str, id);
        }
    }

    pub(crate) fn ensure_sample_budget(
        &self,
        signal: WaveSignalId,
        time: u64,
        delta: u32,
        string_len: usize,
    ) -> WaveDbResult<()> {
        let idx = signal.0 as usize;
        let Some(meta) = self.signals.get(idx) else {
            return Err(WaveDbError::InvalidSignalId(signal));
        };
        let (projected, _) = self.plan_sample_slot(idx, meta.width, time, delta, string_len);
        if projected > self.limits.max_sample_bytes {
            return Err(WaveDbError::MemoryBudgetExceeded {
                limit_bytes: self.limits.max_sample_bytes,
                requested_bytes: projected,
                message: format!(
                    "cumulative waveform sample storage ({projected} bytes) exceeds {} byte limit",
                    self.limits.max_sample_bytes
                ),
            });
        }
        Ok(())
    }

    fn plan_sample_slot(
        &self,
        idx: usize,
        width: u32,
        time: u64,
        delta: u32,
        string_len: usize,
    ) -> (u64, SampleSlot) {
        let new_bytes = sample_bytes_for(width, string_len);
        let samples_vec = &self.samples[idx];
        let (old_bytes, slot) = match samples_vec.last() {
            None => (0, SampleSlot::Push),
            Some(tail) if (time, delta) > (tail.time, tail.delta) => (0, SampleSlot::Push),
            Some(tail) if (time, delta) == (tail.time, tail.delta) => (
                sample_bytes_for(width, tail.string_value.as_ref().map_or(0, String::len)),
                SampleSlot::OverwriteTail,
            ),
            Some(_) => {
                let pos = samples_vec.partition_point(|s| (s.time, s.delta) < (time, delta));
                if let Some(existing) = samples_vec.get(pos) {
                    if (existing.time, existing.delta) == (time, delta) {
                        (
                            sample_bytes_for(
                                width,
                                existing.string_value.as_ref().map_or(0, String::len),
                            ),
                            SampleSlot::OverwriteAt(pos),
                        )
                    } else {
                        (0, SampleSlot::InsertAt(pos))
                    }
                } else {
                    (0, SampleSlot::Push)
                }
            }
        };
        let projected = self
            .total_sample_bytes
            .saturating_sub(old_bytes)
            .saturating_add(new_bytes);
        (projected, slot)
    }

    /// Records a value-change sample for `signal` at `(time, delta)`, keeping per-signal samples
    /// strictly sorted by `(time, delta)`.
    pub fn record_sample(
        &mut self,
        signal: WaveSignalId,
        time: u64,
        delta: u32,
        value: WaveValue,
    ) -> WaveDbResult<()> {
        self.record_sample_internal(signal, time, delta, value, None)
    }

    /// Records a string sample for a [`WaveVarKind::String`] signal at `(time, delta)`.
    pub fn record_string_sample(
        &mut self,
        signal: WaveSignalId,
        time: u64,
        delta: u32,
        text: String,
    ) -> WaveDbResult<()> {
        let placeholder = WaveValue::zero(1, false);
        self.record_sample_internal(signal, time, delta, placeholder, Some(text))
    }

    fn record_sample_internal(
        &mut self,
        signal: WaveSignalId,
        time: u64,
        delta: u32,
        value: WaveValue,
        string_value: Option<String>,
    ) -> WaveDbResult<()> {
        let idx = signal.0 as usize;
        let Some(meta) = self.signals.get(idx) else {
            return Err(WaveDbError::InvalidSignalId(signal));
        };
        let width = meta.width;
        let signed = meta.signed;
        let four_state = meta.four_state;
        let str_len = string_value.as_ref().map_or(0, String::len);
        let (projected, slot) = self.plan_sample_slot(idx, width, time, delta, str_len);
        if projected > self.limits.max_sample_bytes {
            return Err(WaveDbError::MemoryBudgetExceeded {
                limit_bytes: self.limits.max_sample_bytes,
                requested_bytes: projected,
                message: format!(
                    "cumulative waveform sample storage ({projected} bytes) exceeds {} byte limit",
                    self.limits.max_sample_bytes
                ),
            });
        }

        let mut normalized = value.into_resized(width, signed);
        if !four_state {
            normalized = normalized.to_two_state();
        }
        let sample = WaveSample {
            time,
            delta,
            value: normalized,
            string_value,
        };
        let samples_vec = &mut self.samples[idx];
        match slot {
            SampleSlot::Push => samples_vec.push(sample),
            SampleSlot::OverwriteTail => {
                if let Some(tail) = samples_vec.last_mut() {
                    *tail = sample;
                }
            }
            SampleSlot::OverwriteAt(pos) => {
                if let Some(existing) = samples_vec.get_mut(pos) {
                    *existing = sample;
                }
            }
            SampleSlot::InsertAt(pos) => samples_vec.insert(pos, sample),
        }
        self.total_sample_bytes = projected;
        self.end_time = self.end_time.max(time);
        Ok(())
    }

    /// Records a dynamic write attribution event, maintaining `(time, delta)` sorted order.
    pub fn record_attribution(&mut self, attr: DriverAttribution) -> WaveDbResult<()> {
        let idx = attr.signal.0 as usize;
        if idx >= self.signals.len() {
            return Err(WaveDbError::InvalidSignalId(attr.signal));
        }
        for &read_id in &attr.reads {
            if (read_id.0 as usize) >= self.signals.len() {
                return Err(WaveDbError::InvalidSignalId(read_id));
            }
        }
        let new_bytes = attribution_bytes_for(&attr);
        let attrs_vec = &self.attributions[idx];
        let (old_bytes, slot) = match attrs_vec.last() {
            None => (0, SampleSlot::Push),
            Some(tail) if (attr.time, attr.delta) > (tail.time, tail.delta) => {
                (0, SampleSlot::Push)
            }
            Some(tail) if (attr.time, attr.delta) == (tail.time, tail.delta) => {
                (attribution_bytes_for(tail), SampleSlot::OverwriteTail)
            }
            Some(_) => {
                let key = (attr.time, attr.delta);
                let pos = attrs_vec.partition_point(|a| (a.time, a.delta) < key);
                if let Some(existing) = attrs_vec.get(pos) {
                    if (existing.time, existing.delta) == key {
                        (
                            attribution_bytes_for(existing),
                            SampleSlot::OverwriteAt(pos),
                        )
                    } else {
                        (0, SampleSlot::InsertAt(pos))
                    }
                } else {
                    (0, SampleSlot::Push)
                }
            }
        };
        let projected = self
            .total_attribution_bytes
            .saturating_sub(old_bytes)
            .saturating_add(new_bytes);
        if projected > self.limits.max_attribution_bytes {
            return Err(WaveDbError::MemoryBudgetExceeded {
                limit_bytes: self.limits.max_attribution_bytes,
                requested_bytes: projected,
                message: format!(
                    "cumulative attribution storage ({projected} bytes) exceeds {} byte limit",
                    self.limits.max_attribution_bytes
                ),
            });
        }

        self.end_time = self.end_time.max(attr.time);
        let attrs_mut = &mut self.attributions[idx];
        match slot {
            SampleSlot::Push => attrs_mut.push(attr),
            SampleSlot::OverwriteTail => {
                if let Some(tail) = attrs_mut.last_mut() {
                    *tail = attr;
                }
            }
            SampleSlot::OverwriteAt(pos) => {
                if let Some(existing) = attrs_mut.get_mut(pos) {
                    *existing = attr;
                }
            }
            SampleSlot::InsertAt(pos) => attrs_mut.insert(pos, attr),
        }
        self.total_attribution_bytes = projected;
        Ok(())
    }

    /// Appends a static driver edge for fallback causality when dynamic attribution is absent.
    pub fn add_static_driver(
        &mut self,
        signal: WaveSignalId,
        driver: StaticDriver,
    ) -> WaveDbResult<()> {
        let idx = signal.0 as usize;
        if idx >= self.signals.len() {
            return Err(WaveDbError::InvalidSignalId(signal));
        }
        for &read_id in &driver.reads {
            if (read_id.0 as usize) >= self.signals.len() {
                return Err(WaveDbError::InvalidSignalId(read_id));
            }
        }
        let list = &mut self.static_drivers[idx];
        if !list.contains(&driver) {
            list.push(driver);
        }
        Ok(())
    }

    /// Looks up a signal by exact path or unambiguous stripped-range alias.
    #[must_use]
    pub fn signal_id(&self, path: &str) -> Option<WaveSignalId> {
        self.by_path
            .get(path)
            .copied()
            .or_else(|| self.aliases.get(path).copied())
    }

    /// Returns metadata for `id`.
    #[must_use]
    pub fn signal_meta(&self, id: WaveSignalId) -> Option<&WaveSignalMeta> {
        self.signals.get(id.0 as usize)
    }

    /// Returns all registered signals in declaration order.
    #[must_use]
    pub fn signals(&self) -> &[WaveSignalMeta] {
        &self.signals
    }

    /// Returns the total number of registered signals.
    #[must_use]
    pub fn signal_count(&self) -> usize {
        self.signals.len()
    }

    /// Returns the lexicographically sorted `full_path -> WaveSignalId` index.
    #[must_use]
    pub const fn by_path(&self) -> &BTreeMap<String, WaveSignalId> {
        &self.by_path
    }

    /// Returns all samples recorded for `id` in chronological `(time, delta)` order.
    #[must_use]
    pub fn samples(&self, id: WaveSignalId) -> &[WaveSample] {
        self.samples.get(id.0 as usize).map_or(&[], Vec::as_slice)
    }

    /// Returns the settled (last) sample at or before `time`, or `None` if no sample `<= time`.
    #[must_use]
    pub fn sample_at(&self, id: WaveSignalId, time: u64) -> Option<&WaveSample> {
        let list = self.samples.get(id.0 as usize)?;
        let pos = list.partition_point(|s| s.time <= time);
        pos.checked_sub(1).and_then(|idx| list.get(idx))
    }

    /// Returns the sample at or immediately preceding `(time, delta)`, or `None` if no sample `<= (time, delta)`.
    #[must_use]
    pub fn sample_at_delta(&self, id: WaveSignalId, time: u64, delta: u32) -> Option<&WaveSample> {
        let list = self.samples.get(id.0 as usize)?;
        let pos = list.partition_point(|s| (s.time, s.delta) <= (time, delta));
        pos.checked_sub(1).and_then(|idx| list.get(idx))
    }

    /// Returns the settled value at or before `time`, falling back to `meta.init`.
    #[must_use]
    pub fn value_at(&self, id: WaveSignalId, time: u64) -> Option<WaveValue> {
        if let Some(sample) = self.sample_at(id, time) {
            Some(sample.value.clone())
        } else {
            self.signal_meta(id).map(|m| m.init.clone())
        }
    }

    /// Returns the value at or immediately preceding `(time, delta)`, falling back to `meta.init`.
    #[must_use]
    pub fn value_at_delta(&self, id: WaveSignalId, time: u64, delta: u32) -> Option<WaveValue> {
        if let Some(sample) = self.sample_at_delta(id, time, delta) {
            Some(sample.value.clone())
        } else {
            self.signal_meta(id).map(|m| m.init.clone())
        }
    }

    /// Formats a signal's value taking its [`WaveVarKind`] into account (`Real`, `String`, or `Logic`).
    #[must_use]
    pub fn format_value_for_signal(
        &self,
        id: WaveSignalId,
        val: &WaveValue,
        string_val: Option<&str>,
    ) -> String {
        let Some(meta) = self.signal_meta(id) else {
            return val.format_compact_sv();
        };
        match meta.kind {
            WaveVarKind::Real => {
                if let Some(bits) = val.to_u64() {
                    let f = f64::from_bits(bits);
                    format!("{f}")
                } else {
                    val.format_compact_sv()
                }
            }
            WaveVarKind::String => string_val.unwrap_or("").to_string(),
            WaveVarKind::Logic | WaveVarKind::Event => val.format_compact_sv(),
        }
    }

    /// Returns the dynamic write attribution at or immediately preceding `(time, delta)`.
    ///
    /// Prefers an exact `(time, delta)` match; falls back to the latest attribution at `time`
    /// (`<= delta`), or latest attribution `<= time` when queried at a steady-state cycle.
    #[must_use]
    pub fn attribution_at(
        &self,
        id: WaveSignalId,
        time: u64,
        delta: u32,
    ) -> Option<&DriverAttribution> {
        let list = self.attributions.get(id.0 as usize)?;
        let pos = list.partition_point(|a| (a.time, a.delta) <= (time, delta));
        pos.checked_sub(1).and_then(|idx| list.get(idx))
    }

    /// Returns all dynamic attributions recorded for `id`.
    #[must_use]
    pub fn attributions(&self, id: WaveSignalId) -> &[DriverAttribution] {
        self.attributions
            .get(id.0 as usize)
            .map_or(&[], Vec::as_slice)
    }

    /// Returns static driver fallbacks registered for `id`.
    #[must_use]
    pub fn static_drivers(&self, id: WaveSignalId) -> &[StaticDriver] {
        self.static_drivers
            .get(id.0 as usize)
            .map_or(&[], Vec::as_slice)
    }

    /// Matches signals in deterministic `BTreeMap` path order by glob (`*`/`?`), exact path,
    /// or hierarchical scope prefix.
    #[must_use]
    pub fn match_signals(&self, scope_or_glob: &str) -> Vec<WaveSignalId> {
        let query = scope_or_glob.trim();
        if query.is_empty() {
            return self.by_path.values().copied().collect();
        }
        if query.contains('*') || query.contains('?') {
            return self
                .by_path
                .iter()
                .filter(|(path, _)| glob_match(query, path))
                .map(|(_, &id)| id)
                .collect();
        }
        if let Some(id) = self.signal_id(query) {
            return vec![id];
        }
        let prefix = format!("{query}.");
        self.by_path
            .iter()
            .filter(|(path, _)| path.as_str() == query || path.starts_with(&prefix))
            .map(|(_, &id)| id)
            .collect()
    }
}

/// Iterative two-pointer glob matcher supporting `*` (0+ chars) and `?` (1 char).
#[must_use]
pub fn glob_match(pattern: &str, text: &str) -> bool {
    let p: Vec<char> = pattern.chars().collect();
    let t: Vec<char> = text.chars().collect();
    let (mut pat_idx, mut txt_idx) = (0usize, 0usize);
    let (mut star_pat, mut backtrack_txt) = (None, 0usize);

    while txt_idx < t.len() {
        if pat_idx < p.len() && (p[pat_idx] == '?' || p[pat_idx] == t[txt_idx]) {
            pat_idx += 1;
            txt_idx += 1;
        } else if pat_idx < p.len() && p[pat_idx] == '*' {
            star_pat = Some(pat_idx);
            backtrack_txt = txt_idx;
            pat_idx += 1;
        } else if let Some(sp) = star_pat {
            pat_idx = sp + 1;
            backtrack_txt += 1;
            txt_idx = backtrack_txt;
        } else {
            return false;
        }
    }

    while pat_idx < p.len() && p[pat_idx] == '*' {
        pat_idx += 1;
    }
    pat_idx == p.len()
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn live_ingestion_keeps_sorted_samples_and_deltas() {
        let mut db = WaveDb::new();
        let f = db.add_file("rtl/dut.sv");
        assert_eq!(f, 1);
        assert_eq!(db.add_file("rtl/dut.sv"), 1);
        assert_eq!(db.resolve_loc(SourceLoc::UNKNOWN), None);
        assert_eq!(
            db.resolve_loc(SourceLoc {
                file: f,
                line: 42,
                column: 5,
                expansion: None
            }),
            Some("rtl/dut.sv:42".to_string())
        );

        let sig = db.add_signal(WaveSignalSpec::new("top.u0.q", 8)).unwrap();
        // Out-of-order and same-timestamp delta inserts
        db.record_sample(sig, 20, 0, WaveValue::from_u64(8, false, 0xaa))
            .unwrap();
        db.record_sample(sig, 10, 0, WaveValue::from_u64(8, false, 0x01))
            .unwrap();
        db.record_sample(sig, 10, 1, WaveValue::from_u64(8, false, 0x02))
            .unwrap();

        assert_eq!(db.value_at(sig, 5).unwrap(), WaveValue::all_x(8, false));
        assert_eq!(
            db.value_at(sig, 10).unwrap(),
            WaveValue::from_u64(8, false, 0x02)
        );
        assert_eq!(
            db.value_at(sig, 15).unwrap(),
            WaveValue::from_u64(8, false, 0x02)
        );
        assert_eq!(
            db.value_at(sig, 20).unwrap(),
            WaveValue::from_u64(8, false, 0xaa)
        );
        assert_eq!(
            db.value_at_delta(sig, 10, 0).unwrap(),
            WaveValue::from_u64(8, false, 0x01)
        );
        assert_eq!(
            db.value_at_delta(sig, 10, 1).unwrap(),
            WaveValue::from_u64(8, false, 0x02)
        );
        assert_eq!(db.sample_at_delta(sig, 10, 0).unwrap().delta, 0);
    }

    #[test]
    fn alias_registration_removes_ambiguous_multi_slice_aliases() {
        let mut db = WaveDb::new();
        let lo = db
            .add_signal(WaveSignalSpec::new("top.bus[7:0]", 8))
            .unwrap();
        db.register_lookup_alias("top.bus", lo);
        assert_eq!(db.signal_id("top.bus"), Some(lo));

        let hi = db
            .add_signal(WaveSignalSpec::new("top.bus[15:8]", 8))
            .unwrap();
        db.register_lookup_alias("top.bus", hi);
        assert_eq!(db.signal_id("top.bus"), None);
        assert_eq!(db.signal_id("top.bus[7:0]"), Some(lo));
        assert_eq!(db.signal_id("top.bus[15:8]"), Some(hi));
    }

    #[test]
    fn glob_matcher_handles_wildcards_deterministically() {
        assert!(glob_match("top.*.q", "top.u0.q"));
        assert!(glob_match("*state*", "top.u_ctrl.fsm_state"));
        assert!(glob_match("top.u?.data", "top.u0.data"));
        assert!(!glob_match("top.u?.data", "top.u10.data"));
    }
}
