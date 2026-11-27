//! `svrun-wavedb` — Deterministic planar 4-state waveform database and bounded
//! `svrun.evidence/1` Evidence Packet engine for `svrun`.
//!
//! Features:
//! - Pure `std` by default (`default = []`), zero HTTP or LLM-SDK dependencies.
//! - Exact planar `(val, xz)` 4-state [`WaveValue`] matching `svrun::value::StateBuffer`.
//! - Pure-Rust IEEE 1364 / IEEE 1800 VCD reader (`WaveDb::from_vcd_str`, `WaveDb::from_vcd_file`).
//! - Optional Fast Signal Trace (`FST`) reader via `--features fst`.
//! - Optional `serde_json::Value` export via `--features serde`.
//! - All 5 deterministic Evidence Packet seams (`inspect_state`, `active_driver_cone`,
//!   `find_x_origin`, `query_wave_window`, `diff_traces`).

#![forbid(unsafe_code)]

pub mod error;
#[cfg(feature = "fst")]
pub mod fst;
pub mod model;
pub mod packet;
pub mod seams;
pub mod value;
pub mod vcd;

pub use error::{closest_matches, WaveDbError, WaveDbResult};
pub use model::{
    glob_match, init_bytes_for, sample_bytes_for, signal_meta_bytes_for, BranchKind, BranchOutcome,
    DriverAttribution, SourceLoc, StaticDriver, WaveDb, WaveDbLimits, WaveSample, WaveSignalId,
    WaveSignalMeta, WaveSignalSpec, WaveVarKind, WhatIfSignalDiff, WhatIfSummary, XInjectionKind,
    MAX_SIGNAL_WIDTH, MAX_TOTAL_ATTRIBUTION_BYTES, MAX_TOTAL_INIT_BYTES, MAX_TOTAL_SAMPLE_BYTES,
};
pub use packet::{
    ActiveDriverConePayload, DiffTracesPayload, DivergenceEntry, DriverConeNode, EvidenceKind,
    EvidencePacket, EvidencePayload, FindXOriginPayload, FsmDwell, FsmTimeline, FsmTransition,
    InspectSignalEntry, InspectStatePayload, PacketBranchOutcome, ProtocolBurst,
    QueryWaveWindowPayload, SignalWindowSummary, StallInterval, XGuardViolation,
    XOriginCompactSummary, XOriginStep, EVIDENCE_SCHEMA_V1,
};
pub use seams::{
    diff_traces, BurstSpec, FsmSpec, PortMapping, StallCondSpec, TraceMapping, WindowQueryOptions,
};
pub use value::{top_word_mask, word_count, WaveBit4, WaveValue};
