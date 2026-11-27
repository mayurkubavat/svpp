//! Pluggable waveform trace sinks (`TraceSink`), VCD writer, and in-memory live recorder.
//!
//! This module depends **only** on [`crate::error`], [`crate::ir`], and [`crate::value`]
//! (zero dependency on `svlang`), making it directly extractable to a standalone
//! `svrun-wave` crate and directly connectable to a live GUI ring buffer (such as
//! a future `svrun-studio` app or PulseWave Studio).

#[cfg(feature = "fst")]
use std::fs::File;
use std::io::Write;
#[cfg(feature = "fst")]
use std::io::{BufWriter, Seek, SeekFrom};
#[cfg(feature = "fst")]
use std::path::Path;
#[cfg(feature = "fst")]
use std::sync::atomic::AtomicU64;
use std::sync::atomic::{AtomicBool, Ordering as AtomicOrdering};
use std::sync::{Arc, Mutex};

#[cfg(feature = "fst")]
use fst_writer::{
    FstBodyWriter, FstFileType, FstHeaderWriter, FstInfo, FstScopeType, FstSignalId, FstSignalType,
    FstVarDirection, FstVarType, FstWriteError,
};

#[cfg(feature = "fst")]
use crate::error::SimError;
use crate::error::SimResult;
#[cfg(feature = "fst")]
use crate::ir::SignalDecl;
use crate::ir::{BranchKind, ProcessId, ScopeId, SignalId, SimDesign, SourceLoc, StmtId};
use crate::value::Logic4;
#[cfg(feature = "fst")]
use crate::value::{Bit4, NetKind};

/// One dynamic conditional branch decision evaluated along a signal write path.
#[derive(Clone, Debug, PartialEq, Eq)]
pub struct BranchDecision {
    /// Source location of the branch condition or case arm.
    pub loc: SourceLoc,
    /// Conditional construct kind (`If`, `Case`, or `Ternary`).
    pub kind: BranchKind,
    /// Compact source condition or case arm pattern text.
    pub condition: String,
    /// Compact evaluated value string of the branch predicate or discriminant.
    pub evaluated: String,
    /// Whether this branch arm was taken.
    pub taken: bool,
}

/// Runtime provenance record for a single committed signal value change.
#[derive(Clone, Debug, PartialEq, Eq)]
pub struct WriteAttribution {
    /// Simulation timestamp when the write committed.
    pub time: u64,
    /// Zero-based delta cycle within `time`.
    pub delta: u32,
    /// Signal whose value changed.
    pub signal: SignalId,
    /// Process that originated the write (`ProcessId(u32::MAX)` for external `force`/`release`/`deposit`).
    pub process: ProcessId,
    /// Statement or ternary expression ID in [`SimDesign::stmt_table`] if known.
    pub stmt_id: Option<StmtId>,
    /// Source location of the originating statement if known.
    pub loc: Option<SourceLoc>,
    /// Dynamic enclosing branch decisions active when this write was computed.
    pub branches: Vec<BranchDecision>,
}

/// Streaming trace callback interface driven by the simulation kernel.
pub trait TraceSink {
    /// Emits design hierarchy and signal declarations before time 0 starts.
    fn on_header(&mut self, design: &SimDesign) -> SimResult<()>;

    /// Records the initial time-0 signal snapshot.
    fn on_initial(&mut self, values: &[(SignalId, Logic4)]) -> SimResult<()>;

    /// Advances the trace timestamp to `time`.
    fn on_time(&mut self, time: u64) -> SimResult<()>;

    /// Records a value change on `signal` at the current timestamp.
    fn on_change(&mut self, signal: SignalId, value: &Logic4) -> SimResult<()>;

    /// Flushes and finalizes the trace at `end_time`.
    fn on_finish(&mut self, end_time: u64) -> SimResult<()>;

    /// Returns `true` if this sink wants runtime write and branch attribution callbacks.
    ///
    /// Default returns `false` so file-only and null sinks incur zero attribution overhead.
    fn wants_attribution(&self) -> bool {
        false
    }

    /// Records runtime write provenance immediately after [`TraceSink::on_change`].
    fn on_write_attribution(&mut self, _attr: &WriteAttribution) {}
}

/// Zero-overhead trace sink that discards all events.
#[derive(Clone, Copy, Debug, Default)]
pub struct NullSink;

impl TraceSink for NullSink {
    fn on_header(&mut self, _design: &SimDesign) -> SimResult<()> {
        Ok(())
    }

    fn on_initial(&mut self, _values: &[(SignalId, Logic4)]) -> SimResult<()> {
        Ok(())
    }

    fn on_time(&mut self, _time: u64) -> SimResult<()> {
        Ok(())
    }

    fn on_change(&mut self, _signal: SignalId, _value: &Logic4) -> SimResult<()> {
        Ok(())
    }

    fn on_finish(&mut self, _end_time: u64) -> SimResult<()> {
        Ok(())
    }
}

/// One recorded timestamped signal transition in [`MemoryTraceSink`].
#[derive(Clone, Debug, PartialEq, Eq)]
pub struct TraceEvent {
    /// Simulation tick when the transition occurred.
    pub time: u64,
    /// Changed signal ID.
    pub signal: SignalId,
    /// New 4-state value.
    pub value: Logic4,
}

/// In-memory trace sink capturing every transition for tests, MCP queries, or live GUI streaming.
#[derive(Clone, Debug, Default)]
pub struct MemoryTraceSink {
    current_time: u64,
    collect_attribution: bool,
    last_change_idx: Option<usize>,
    event_attr_counts: Vec<usize>,
    /// Recorded signal change events in chronological order.
    pub events: Vec<TraceEvent>,
    /// Recorded runtime write attribution events when attribution collection is enabled.
    pub attributions: Vec<WriteAttribution>,
    /// Final simulation timestamp seen in [`TraceSink::on_finish`].
    pub end_time: u64,
}

impl MemoryTraceSink {
    /// Creates an in-memory trace sink with explicit attribution collection setting.
    #[must_use]
    pub fn with_attribution(enabled: bool) -> Self {
        Self {
            collect_attribution: enabled,
            ..Self::default()
        }
    }

    /// Enables or disables runtime write attribution collection.
    pub fn set_attribution(&mut self, enabled: bool) {
        self.collect_attribution = enabled;
    }

    /// Returns the exact count of [`WriteAttribution`] records emitted for each recorded [`TraceEvent`].
    #[must_use]
    pub fn event_attr_counts(&self) -> &[usize] {
        &self.event_attr_counts
    }
}

impl TraceSink for MemoryTraceSink {
    fn on_header(&mut self, _design: &SimDesign) -> SimResult<()> {
        Ok(())
    }

    fn on_initial(&mut self, values: &[(SignalId, Logic4)]) -> SimResult<()> {
        self.last_change_idx = None;
        for (sig, val) in values {
            self.events.push(TraceEvent {
                time: 0,
                signal: *sig,
                value: val.clone(),
            });
            self.event_attr_counts.push(0);
        }
        Ok(())
    }

    fn on_time(&mut self, time: u64) -> SimResult<()> {
        self.current_time = time;
        self.last_change_idx = None;
        Ok(())
    }

    fn on_change(&mut self, signal: SignalId, value: &Logic4) -> SimResult<()> {
        self.events.push(TraceEvent {
            time: self.current_time,
            signal,
            value: value.clone(),
        });
        self.event_attr_counts.push(0);
        self.last_change_idx = Some(self.events.len() - 1);
        Ok(())
    }

    fn on_finish(&mut self, end_time: u64) -> SimResult<()> {
        self.end_time = end_time;
        self.last_change_idx = None;
        Ok(())
    }

    fn wants_attribution(&self) -> bool {
        self.collect_attribution
    }

    fn on_write_attribution(&mut self, attr: &WriteAttribution) {
        if self.collect_attribution {
            self.attributions.push(attr.clone());
            if let Some(idx) = self.last_change_idx {
                if self
                    .events
                    .get(idx)
                    .is_some_and(|e| e.time == attr.time && e.signal == attr.signal)
                {
                    if let Some(c) = self.event_attr_counts.get_mut(idx) {
                        *c = c.saturating_add(1);
                    }
                }
            }
        }
    }
}

/// Thread-safe handle to a shared [`MemoryTraceSink`] for live queries alongside file dumping.
#[derive(Clone, Debug, Default)]
pub struct SharedMemorySink {
    inner: Arc<Mutex<MemoryTraceSink>>,
    attr_enabled: Arc<AtomicBool>,
}

impl SharedMemorySink {
    /// Creates a new empty [`SharedMemorySink`] with attribution disabled.
    #[must_use]
    pub fn new() -> Self {
        Self::default()
    }

    /// Creates a new [`SharedMemorySink`] with explicit attribution collection setting.
    #[must_use]
    pub fn with_attribution(enabled: bool) -> Self {
        Self {
            inner: Arc::new(Mutex::new(MemoryTraceSink::with_attribution(enabled))),
            attr_enabled: Arc::new(AtomicBool::new(enabled)),
        }
    }

    /// Enables or disables runtime write attribution collection.
    pub fn set_attribution(&self, enabled: bool) {
        self.attr_enabled.store(enabled, AtomicOrdering::Relaxed);
        if let Ok(mut g) = self.inner.lock() {
            g.set_attribution(enabled);
        }
    }

    /// Clones a snapshot of all recorded [`TraceEvent`]s so far.
    #[must_use]
    pub fn events_snapshot(&self) -> Vec<TraceEvent> {
        self.inner
            .lock()
            .map(|guard| guard.events.clone())
            .unwrap_or_default()
    }

    /// Number of recorded transition events.
    #[must_use]
    pub fn event_count(&self) -> usize {
        self.inner.lock().map_or(0, |g| g.events.len())
    }

    /// Clones a snapshot of all recorded [`WriteAttribution`] entries so far.
    #[must_use]
    pub fn attributions_snapshot(&self) -> Vec<WriteAttribution> {
        self.inner
            .lock()
            .map(|guard| guard.attributions.clone())
            .unwrap_or_default()
    }

    /// Number of recorded write attribution entries.
    #[must_use]
    pub fn attribution_count(&self) -> usize {
        self.inner.lock().map_or(0, |g| g.attributions.len())
    }

    /// Clones a snapshot of per-event attribution counts aligned 1:1 with [`Self::events_snapshot`].
    #[must_use]
    pub fn event_attr_counts_snapshot(&self) -> Vec<usize> {
        self.inner
            .lock()
            .map(|guard| guard.event_attr_counts().to_vec())
            .unwrap_or_default()
    }
}

impl TraceSink for SharedMemorySink {
    fn on_header(&mut self, design: &SimDesign) -> SimResult<()> {
        if let Ok(mut g) = self.inner.lock() {
            g.on_header(design)?;
        }
        Ok(())
    }

    fn on_initial(&mut self, values: &[(SignalId, Logic4)]) -> SimResult<()> {
        if let Ok(mut g) = self.inner.lock() {
            g.on_initial(values)?;
        }
        Ok(())
    }

    fn on_time(&mut self, time: u64) -> SimResult<()> {
        if let Ok(mut g) = self.inner.lock() {
            g.on_time(time)?;
        }
        Ok(())
    }

    fn on_change(&mut self, signal: SignalId, value: &Logic4) -> SimResult<()> {
        if let Ok(mut g) = self.inner.lock() {
            g.on_change(signal, value)?;
        }
        Ok(())
    }

    fn on_finish(&mut self, end_time: u64) -> SimResult<()> {
        if let Ok(mut g) = self.inner.lock() {
            g.on_finish(end_time)?;
        }
        Ok(())
    }

    fn wants_attribution(&self) -> bool {
        self.attr_enabled.load(AtomicOrdering::Relaxed)
    }

    fn on_write_attribution(&mut self, attr: &WriteAttribution) {
        if !self.wants_attribution() {
            return;
        }
        if let Ok(mut g) = self.inner.lock() {
            g.on_write_attribution(attr);
        }
    }
}

/// Fan-out [`TraceSink`] forwarding every event to two downstream sinks (e.g. VCD + live index).
pub struct TeeSink {
    first: Box<dyn TraceSink>,
    second: Box<dyn TraceSink>,
}

impl TeeSink {
    /// Combines two trace sinks so both receive identical header, change, and finish events.
    #[must_use]
    pub fn new(first: Box<dyn TraceSink>, second: Box<dyn TraceSink>) -> Self {
        Self { first, second }
    }
}

impl TraceSink for TeeSink {
    fn on_header(&mut self, design: &SimDesign) -> SimResult<()> {
        self.first.on_header(design)?;
        self.second.on_header(design)
    }

    fn on_initial(&mut self, values: &[(SignalId, Logic4)]) -> SimResult<()> {
        self.first.on_initial(values)?;
        self.second.on_initial(values)
    }

    fn on_time(&mut self, time: u64) -> SimResult<()> {
        self.first.on_time(time)?;
        self.second.on_time(time)
    }

    fn on_change(&mut self, signal: SignalId, value: &Logic4) -> SimResult<()> {
        self.first.on_change(signal, value)?;
        self.second.on_change(signal, value)
    }

    fn on_finish(&mut self, end_time: u64) -> SimResult<()> {
        self.first.on_finish(end_time)?;
        self.second.on_finish(end_time)
    }

    fn wants_attribution(&self) -> bool {
        self.first.wants_attribution() || self.second.wants_attribution()
    }

    fn on_write_attribution(&mut self, attr: &WriteAttribution) {
        if self.first.wants_attribution() {
            self.first.on_write_attribution(attr);
        }
        if self.second.wants_attribution() {
            self.second.on_write_attribution(attr);
        }
    }
}

/// Streaming IEEE 1364 Value Change Dump (VCD) writer.
pub struct VcdSink<W: Write> {
    writer: W,
    ids: Vec<String>,
    last_time: Option<u64>,
    header_written: bool,
}

impl<W: Write> VcdSink<W> {
    /// Wraps any [`Write`] destination (file, `Vec<u8>`, buffered pipe) as a VCD sink.
    #[must_use]
    pub fn new(writer: W) -> Self {
        Self {
            writer,
            ids: Vec::new(),
            last_time: None,
            header_written: false,
        }
    }

    /// Consumes the sink and returns the underlying writer.
    #[must_use]
    pub fn into_inner(self) -> W {
        self.writer
    }

    fn emit_scope(&mut self, design: &SimDesign, scope_id: ScopeId) -> SimResult<()> {
        let Some(scope) = design.scope(scope_id) else {
            return Ok(());
        };
        writeln!(self.writer, "$scope module {} $end", scope.name)?;
        for &sig_id in &scope.signals {
            if let Some(sig) = design.signal(sig_id) {
                let kind = if sig.is_net { "wire" } else { "reg" };
                let code = &self.ids[sig_id.0 as usize];
                writeln!(
                    self.writer,
                    "$var {kind} {} {code} {} $end",
                    sig.width, sig.name
                )?;
            }
        }
        for &child in &scope.children {
            self.emit_scope(design, child)?;
        }
        writeln!(self.writer, "$upscope $end")?;
        Ok(())
    }

    fn write_value(&mut self, signal: SignalId, value: &Logic4) -> SimResult<()> {
        let Some(code) = self.ids.get(signal.0 as usize) else {
            return Ok(());
        };
        if value.width() == 1 {
            writeln!(self.writer, "{}{code}", value.bit(0).to_char())?;
        } else {
            writeln!(self.writer, "b{} {code}", value.to_vcd_bits())?;
        }
        Ok(())
    }
}

impl<W: Write> TraceSink for VcdSink<W> {
    fn on_header(&mut self, design: &SimDesign) -> SimResult<()> {
        if self.header_written {
            return Ok(());
        }
        self.ids = (0..design.signals.len()).map(vcd_id_code).collect();
        writeln!(
            self.writer,
            "$version svrun {} $end",
            env!("CARGO_PKG_VERSION")
        )?;
        writeln!(self.writer, "$timescale 1ns $end")?;
        for scope in &design.scopes {
            if scope.parent.is_none() {
                self.emit_scope(design, scope.id)?;
            }
        }
        writeln!(self.writer, "$enddefinitions $end")?;
        self.header_written = true;
        Ok(())
    }

    fn on_initial(&mut self, values: &[(SignalId, Logic4)]) -> SimResult<()> {
        writeln!(self.writer, "#0")?;
        self.last_time = Some(0);
        writeln!(self.writer, "$dumpvars")?;
        for (sig, val) in values {
            self.write_value(*sig, val)?;
        }
        writeln!(self.writer, "$end")?;
        Ok(())
    }

    fn on_time(&mut self, time: u64) -> SimResult<()> {
        if self.last_time != Some(time) {
            writeln!(self.writer, "#{time}")?;
            self.last_time = Some(time);
        }
        Ok(())
    }

    fn on_change(&mut self, signal: SignalId, value: &Logic4) -> SimResult<()> {
        self.write_value(signal, value)
    }

    fn on_finish(&mut self, end_time: u64) -> SimResult<()> {
        if self.last_time != Some(end_time) {
            writeln!(self.writer, "#{end_time}")?;
            self.last_time = Some(end_time);
        }
        self.writer.flush()?;
        Ok(())
    }
}

/// Encodes a dense signal index into a compact printable ASCII VCD identifier (`!`..`~`, base 94).
#[must_use]
fn vcd_id_code(mut idx: usize) -> String {
    let mut chars = Vec::new();
    loop {
        let rem = (idx % 94) as u8;
        chars.push((b'!' + rem) as char);
        idx /= 94;
        if idx == 0 {
            break;
        }
        idx -= 1;
    }
    chars.into_iter().collect()
}

#[cfg(feature = "fst")]
const FST_HIERARCHY_NAME_MAX_LEN: usize = 512;

#[cfg(feature = "fst")]
const FST_FLUSH_THRESHOLD_BYTES: usize = 64 * 1024 * 1024;

#[cfg(feature = "fst")]
struct OffsetWriter<W: Write + Seek> {
    inner: W,
    pos: Arc<AtomicU64>,
}

#[cfg(feature = "fst")]
impl<W: Write + Seek> Write for OffsetWriter<W> {
    fn write(&mut self, buf: &[u8]) -> std::io::Result<usize> {
        let n = self.inner.write(buf)?;
        self.pos.fetch_add(n as u64, AtomicOrdering::Relaxed);
        Ok(n)
    }

    fn flush(&mut self) -> std::io::Result<()> {
        self.inner.flush()
    }
}

#[cfg(feature = "fst")]
impl<W: Write + Seek> Seek for OffsetWriter<W> {
    fn seek(&mut self, pos: SeekFrom) -> std::io::Result<u64> {
        let next = self.inner.seek(pos)?;
        self.pos.store(next, AtomicOrdering::Relaxed);
        Ok(next)
    }
}

#[cfg(feature = "fst")]
const fn uleb128_len(mut v: u64) -> u64 {
    let mut len = 1;
    while v >= 0x80 {
        v >>= 7;
        len += 1;
    }
    len
}

#[cfg(feature = "fst")]
fn patch_fst_t0_frame<W: Write + Seek>(
    writer: &mut W,
    vc0_block_pos: u64,
    t0_frame: &[u8],
    fst_signal_count: u64,
) -> SimResult<()> {
    // Layout of `fst-writer` 0.3.2 section 0 (`write_value_change_section` + `write_frame`):
    // 1 byte BlockType + 32 bytes (section_len, start_time, end_time, memory_required)
    // + 2 * varint(frame.len()) + varint(num_signals) + raw uncompressed frame bytes.
    let frame_len = t0_frame.len() as u64;
    let frame_offset =
        vc0_block_pos + 1 + 32 + 2 * uleb128_len(frame_len) + uleb128_len(fst_signal_count);
    let saved_pos = writer.stream_position()?;
    writer.seek(SeekFrom::Start(frame_offset))?;
    writer.write_all(t0_frame)?;
    writer.seek(SeekFrom::Start(saved_pos))?;
    Ok(())
}

#[cfg(feature = "fst")]
enum FstState<W: Write + Seek> {
    Header(W),
    Body(Box<FstBodyWriter<OffsetWriter<W>>>),
    Finished(W),
    Invalid,
}

/// Streaming Fast Signal Trace (FST) writer backed by `fst-writer`.
///
/// Available when compiled with `--features fst`. Defers header serialization
/// until [`TraceSink::on_header`] so construction is infallible and preserves
/// stream offset `0` required by the FST container format.
///
/// # Single-Finalization Semantics
///
/// [`TraceSink::on_finish`] consumes the underlying `FstBodyWriter` (`fst-writer`
/// moves it out on `finish()`), permanently finalizing and flushing the FST
/// header and stream. Because `on_finish` is invoked when a simulation hits a
/// `TimeLimit` stop, interactive multi-run resumption after a `TimeLimit`
/// (`run_until` followed by another `run_until` or `step`) is not supported
/// when FST tracing is active; subsequent `on_time` or `on_change` calls
/// return [`SimError::Runtime`].
#[cfg(feature = "fst")]
pub struct FstSink<W: Write + Seek> {
    state: FstState<W>,
    signals: Vec<Option<(FstSignalId, u32, usize)>>,
    last_time: u64,
    has_advanced_time: bool,
    t0_frame: Vec<u8>,
    fst_signal_count: u64,
    vc0_block_pos: u64,
    encode_buf: Vec<u8>,
}

#[cfg(feature = "fst")]
impl<W: Write + Seek> FstSink<W> {
    /// Wraps any [`Write`] + [`Seek`] destination (file, [`BufWriter`], `Cursor<Vec<u8>>`) as an [`FstSink`].
    #[must_use]
    pub fn new(writer: W) -> Self {
        Self {
            state: FstState::Header(writer),
            signals: Vec::new(),
            last_time: 0,
            has_advanced_time: false,
            t0_frame: Vec::new(),
            fst_signal_count: 0,
            vc0_block_pos: 0,
            encode_buf: Vec::new(),
        }
    }

    /// Consumes the sink and returns the underlying writer when not in an active or poisoned state.
    ///
    /// Returns `Some(writer)` before [`TraceSink::on_header`] or after [`TraceSink::on_finish`],
    /// and `None` if the stream is still open in the body state or failed mid-transition.
    #[must_use]
    pub fn into_inner(mut self) -> Option<W> {
        match std::mem::replace(&mut self.state, FstState::Invalid) {
            FstState::Header(w) | FstState::Finished(w) => Some(w),
            FstState::Body(_) | FstState::Invalid => None,
        }
    }
}

#[cfg(feature = "fst")]
impl FstSink<BufWriter<File>> {
    /// Creates an FST output file at `path` wrapped in a [`BufWriter`].
    pub fn create(path: impl AsRef<Path>) -> SimResult<Self> {
        let file = File::create(path)?;
        Ok(Self::new(BufWriter::new(file)))
    }
}

#[cfg(feature = "fst")]
impl<W: Write + Seek> Drop for FstSink<W> {
    fn drop(&mut self) {
        if let FstState::Body(body) = std::mem::replace(&mut self.state, FstState::Invalid) {
            if let Ok(wrapped) = body.finish() {
                let mut writer = wrapped.inner;
                if !self.has_advanced_time && !self.t0_frame.is_empty() {
                    let _ = patch_fst_t0_frame(
                        &mut writer,
                        self.vc0_block_pos,
                        &self.t0_frame,
                        self.fst_signal_count,
                    );
                }
                let _ = writer.flush();
            }
        }
    }
}

#[cfg(feature = "fst")]
fn map_fst_err(err: FstWriteError) -> SimError {
    match err {
        FstWriteError::Io(io_err) => SimError::Io(io_err),
        other => SimError::Runtime(format!("FST trace error: {other}")),
    }
}

#[cfg(feature = "fst")]
const fn fst_var_type(sig: &SignalDecl) -> FstVarType {
    match sig.net_kind {
        Some(NetKind::Wire) => FstVarType::Wire,
        Some(NetKind::Tri) => FstVarType::Tri,
        Some(NetKind::Tri0) => FstVarType::Tri0,
        Some(NetKind::Tri1) => FstVarType::Tri1,
        None if sig.is_net => FstVarType::Wire,
        None if sig.four_state => {
            if sig.signed && sig.width == 32 {
                FstVarType::Integer
            } else {
                FstVarType::Logic
            }
        }
        None if sig.signed => match sig.width {
            8 => FstVarType::Byte,
            16 => FstVarType::ShortInt,
            32 => FstVarType::Int,
            64 => FstVarType::LongInt,
            _ => FstVarType::Bit,
        },
        None => FstVarType::Bit,
    }
}

#[cfg(feature = "fst")]
fn validate_fst_name(kind: &str, name: &str) -> SimResult<()> {
    if name.len() > FST_HIERARCHY_NAME_MAX_LEN {
        return Err(SimError::Runtime(format!(
            "FST {kind} name exceeds {FST_HIERARCHY_NAME_MAX_LEN} bytes ({} bytes)",
            name.len()
        )));
    }
    if name.as_bytes().contains(&0) {
        return Err(SimError::Runtime(format!(
            "FST {kind} name contains interior NUL byte"
        )));
    }
    Ok(())
}

#[cfg(feature = "fst")]
fn encode_logic4(value: &Logic4, width: u32, buf: &mut Vec<u8>) {
    let len = width as usize;
    buf.clear();
    buf.reserve(len);
    for bit_idx in (0..width).rev() {
        let ch = match value.bit(bit_idx) {
            Bit4::Zero => b'0',
            Bit4::One => b'1',
            Bit4::X => b'x',
            Bit4::Z => b'z',
        };
        buf.push(ch);
    }
}

#[cfg(feature = "fst")]
fn emit_fst_scope<W: Write + Seek>(
    header: &mut FstHeaderWriter<W>,
    design: &SimDesign,
    scope_id: ScopeId,
    visited: &mut [bool],
    signals: &mut [Option<(FstSignalId, u32, usize)>],
    t0_frame: &mut Vec<u8>,
    fst_signal_count: &mut u64,
) -> SimResult<()> {
    let idx = scope_id.0 as usize;
    let Some(seen) = visited.get_mut(idx) else {
        return Err(SimError::Runtime(format!(
            "FST scope id {} out of bounds",
            scope_id.0
        )));
    };
    if *seen {
        return Err(SimError::Runtime(format!(
            "cycle detected in FST scope hierarchy at scope id {}",
            scope_id.0
        )));
    }
    *seen = true;

    let Some(scope) = design.scope(scope_id) else {
        return Ok(());
    };
    validate_fst_name("scope", &scope.name)?;
    validate_fst_name("component", &scope.module)?;
    header
        .scope(&scope.name, &scope.module, FstScopeType::Module)
        .map_err(map_fst_err)?;

    for &sig_id in &scope.signals {
        if let Some(sig) = design.signal(sig_id) {
            validate_fst_name("signal", &sig.name)?;
            let width = sig.width.max(1);
            let var_type = fst_var_type(sig);
            let fst_id = header
                .var(
                    &sig.name,
                    FstSignalType::bit_vec(width),
                    var_type,
                    FstVarDirection::Implicit,
                    None,
                )
                .map_err(map_fst_err)?;
            let frame_offset = t0_frame.len();
            t0_frame.resize(frame_offset + width as usize, b'x');
            *fst_signal_count += 1;
            if let Some(slot) = signals.get_mut(sig_id.0 as usize) {
                *slot = Some((fst_id, width, frame_offset));
            }
        }
    }

    for &child in &scope.children {
        emit_fst_scope(
            header,
            design,
            child,
            visited,
            signals,
            t0_frame,
            fst_signal_count,
        )?;
    }

    header.up_scope().map_err(map_fst_err)?;
    Ok(())
}

#[cfg(feature = "fst")]
impl<W: Write + Seek> TraceSink for FstSink<W> {
    fn on_header(&mut self, design: &SimDesign) -> SimResult<()> {
        match &self.state {
            FstState::Body(_) => return Ok(()),
            FstState::Finished(_) | FstState::Invalid => {
                return Err(SimError::Runtime(
                    "FST sink cannot emit header after finish or failure".to_string(),
                ));
            }
            FstState::Header(_) => {}
        }

        let FstState::Header(mut writer) = std::mem::replace(&mut self.state, FstState::Invalid)
        else {
            return Err(SimError::Runtime("FST sink invalid state".to_string()));
        };

        let info = FstInfo {
            start_time: 0,
            timescale_exponent: -9,
            version: format!("svrun {}", env!("CARGO_PKG_VERSION")),
            date: String::new(),
            file_type: FstFileType::Verilog,
        };

        let initial_pos = writer.stream_position()?;
        if initial_pos != 0 {
            return Err(SimError::Runtime(format!(
                "FST sink requires initial stream position 0, got {initial_pos}"
            )));
        }
        let pos = Arc::new(AtomicU64::new(initial_pos));
        let wrapped = OffsetWriter {
            inner: writer,
            pos: Arc::clone(&pos),
        };
        let mut header = FstHeaderWriter::new(wrapped, &info).map_err(map_fst_err)?;
        self.signals = vec![None; design.signals.len()];
        self.t0_frame.clear();
        self.fst_signal_count = 0;
        self.has_advanced_time = false;
        self.vc0_block_pos = 0;
        let mut visited = vec![false; design.scopes.len()];

        for scope in &design.scopes {
            if scope.parent.is_none() {
                emit_fst_scope(
                    &mut header,
                    design,
                    scope.id,
                    &mut visited,
                    &mut self.signals,
                    &mut self.t0_frame,
                    &mut self.fst_signal_count,
                )?;
            }
        }

        let body = header.finish().map_err(map_fst_err)?;
        self.vc0_block_pos = pos.load(AtomicOrdering::Relaxed);
        self.state = FstState::Body(Box::new(body));
        self.last_time = 0;
        Ok(())
    }

    fn on_initial(&mut self, values: &[(SignalId, Logic4)]) -> SimResult<()> {
        let FstState::Body(body) = &mut self.state else {
            return Err(SimError::Runtime(
                "FST sink received initial values outside body state".to_string(),
            ));
        };
        for (sig_id, value) in values {
            let Some((fst_id, width, frame_offset)) =
                self.signals.get(sig_id.0 as usize).copied().flatten()
            else {
                continue;
            };
            encode_logic4(value, width, &mut self.encode_buf);
            if !self.has_advanced_time {
                if let Some(dst) = self
                    .t0_frame
                    .get_mut(frame_offset..frame_offset + width as usize)
                {
                    dst.copy_from_slice(&self.encode_buf);
                }
            }
            body.signal_change(fst_id, &self.encode_buf)
                .map_err(map_fst_err)?;
        }
        Ok(())
    }

    fn on_time(&mut self, time: u64) -> SimResult<()> {
        let FstState::Body(body) = &mut self.state else {
            return Err(SimError::Runtime(
                "FST sink received time change outside body state".to_string(),
            ));
        };
        if time == self.last_time {
            return Ok(());
        }
        if time > self.last_time && self.last_time > 0 && body.size() >= FST_FLUSH_THRESHOLD_BYTES {
            body.flush().map_err(map_fst_err)?;
        }
        body.time_change(time).map_err(map_fst_err)?;
        if time > self.last_time {
            self.last_time = time;
            if !self.has_advanced_time {
                self.has_advanced_time = true;
                self.t0_frame.clear();
                self.t0_frame.shrink_to_fit();
            }
        }
        Ok(())
    }

    fn on_change(&mut self, signal: SignalId, value: &Logic4) -> SimResult<()> {
        let FstState::Body(body) = &mut self.state else {
            return Err(SimError::Runtime(
                "FST sink received signal change outside body state".to_string(),
            ));
        };
        let Some((fst_id, width, frame_offset)) =
            self.signals.get(signal.0 as usize).copied().flatten()
        else {
            return Ok(());
        };
        encode_logic4(value, width, &mut self.encode_buf);
        if !self.has_advanced_time {
            if let Some(dst) = self
                .t0_frame
                .get_mut(frame_offset..frame_offset + width as usize)
            {
                dst.copy_from_slice(&self.encode_buf);
            }
        }
        body.signal_change(fst_id, &self.encode_buf)
            .map_err(map_fst_err)?;
        Ok(())
    }

    fn on_finish(&mut self, end_time: u64) -> SimResult<()> {
        match &self.state {
            FstState::Finished(_) => return Ok(()),
            FstState::Header(_) | FstState::Invalid => {
                return Err(SimError::Runtime(
                    "FST sink cannot finish before header initialization".to_string(),
                ));
            }
            FstState::Body(_) => {}
        }

        let FstState::Body(mut body) = std::mem::replace(&mut self.state, FstState::Invalid) else {
            return Err(SimError::Runtime("FST sink invalid state".to_string()));
        };

        if end_time > self.last_time {
            body.time_change(end_time).map_err(map_fst_err)?;
            self.last_time = end_time;
            if !self.has_advanced_time {
                self.has_advanced_time = true;
                self.t0_frame.clear();
                self.t0_frame.shrink_to_fit();
            }
        }
        let mut writer = body.finish().map_err(map_fst_err)?.inner;
        if !self.has_advanced_time && !self.t0_frame.is_empty() {
            patch_fst_t0_frame(
                &mut writer,
                self.vc0_block_pos,
                &self.t0_frame,
                self.fst_signal_count,
            )?;
        }
        writer.flush()?;
        self.state = FstState::Finished(writer);
        Ok(())
    }
}

#[cfg(all(test, feature = "fst"))]
mod fst_tests {
    use std::io::Cursor;

    use fst_reader::{FstFilter, FstHierarchyEntry, FstReader, FstSignalValue, FstVarType};

    use super::{FstSink, TraceSink};
    use crate::error::SimError;
    use crate::ir::{ScopeId, ScopeInfo, SignalDecl, SignalId, SimDesign};
    use crate::value::{Bit4, Logic4, NetKind};

    fn make_signal(
        id: u32,
        name: &str,
        scope: ScopeId,
        width: u32,
        four_state: bool,
        is_net: bool,
        net_kind: Option<NetKind>,
    ) -> SignalDecl {
        let full_path = if scope.0 == 0 {
            format!("top.{name}")
        } else {
            format!("top.u_sub.{name}")
        };
        SignalDecl {
            id: SignalId(id),
            name: name.to_string(),
            full_path,
            scope,
            width,
            signed: false,
            four_state,
            is_net,
            net_kind,
            init: if is_net {
                Logic4::all_z(width, false)
            } else if four_state {
                Logic4::all_x(width, false)
            } else {
                Logic4::zero(width, false)
            },
        }
    }

    fn sample_design() -> SimDesign {
        let top = ScopeId(0);
        let sub = ScopeId(1);
        SimDesign {
            top: "top".to_string(),
            scopes: vec![
                ScopeInfo {
                    id: top,
                    name: "top".to_string(),
                    full_path: "top".to_string(),
                    module: "top_mod".to_string(),
                    parent: None,
                    children: vec![sub],
                    signals: vec![SignalId(0), SignalId(1), SignalId(2), SignalId(3)],
                },
                ScopeInfo {
                    id: sub,
                    name: "u_sub".to_string(),
                    full_path: "top.u_sub".to_string(),
                    module: "sub_mod".to_string(),
                    parent: Some(top),
                    children: vec![],
                    signals: vec![SignalId(4), SignalId(5), SignalId(6)],
                },
            ],
            signals: vec![
                make_signal(0, "clk", top, 1, true, false, None),
                make_signal(1, "bus_w", top, 8, true, true, Some(NetKind::Wire)),
                make_signal(2, "tri_n", top, 1, true, true, Some(NetKind::Tri)),
                make_signal(3, "wide128", top, 128, true, false, None),
                make_signal(4, "pd0", sub, 1, true, true, Some(NetKind::Tri0)),
                make_signal(5, "pu1", sub, 1, true, true, Some(NetKind::Tri1)),
                make_signal(6, "flag", sub, 1, false, false, None),
            ],
            ..SimDesign::default()
        }
    }

    #[test]
    fn fst_roundtrip_hierarchy_types_and_four_state() {
        let design = sample_design();
        let mut sink = FstSink::new(Cursor::new(Vec::<u8>::new()));

        let wide_init = {
            let mut v = Logic4::zero(128, false);
            v.set_bit(127, Bit4::One);
            v.set_bit(126, Bit4::X);
            v.set_bit(64, Bit4::Z);
            v.set_bit(0, Bit4::One);
            v
        };
        let wide_next = {
            let mut v = Logic4::all_z(128, false);
            v.set_bit(127, Bit4::Zero);
            v.set_bit(63, Bit4::One);
            v.set_bit(1, Bit4::X);
            v.set_bit(0, Bit4::Zero);
            v
        };

        let bus_t0 = Logic4::parse_sv_literal("8'b10zx_01xz").unwrap();
        let bus_t5 = Logic4::parse_sv_literal("8'hA5").unwrap();

        sink.on_header(&design).unwrap();
        sink.on_initial(&[
            (SignalId(0), Logic4::zero(1, false)),
            (SignalId(1), bus_t0),
            (SignalId(2), Logic4::all_z(1, false)),
            (SignalId(3), wide_init.clone()),
            (SignalId(4), Logic4::zero(1, false)),
            (SignalId(5), Logic4::from_bool(true)),
            (SignalId(6), Logic4::zero(1, false)),
        ])
        .unwrap();

        sink.on_time(0).unwrap();
        sink.on_change(SignalId(0), &Logic4::from_bool(true))
            .unwrap();
        sink.on_time(5).unwrap();
        sink.on_change(SignalId(0), &Logic4::zero(1, false))
            .unwrap();
        sink.on_change(SignalId(1), &bus_t5).unwrap();
        sink.on_change(SignalId(2), &Logic4::all_x(1, false))
            .unwrap();
        sink.on_time(10).unwrap();
        sink.on_change(SignalId(3), &wide_next.clone()).unwrap();
        sink.on_change(SignalId(6), &Logic4::from_bool(true))
            .unwrap();
        sink.on_finish(15).unwrap();

        let mut cursor = sink.into_inner().unwrap();
        cursor.set_position(0);
        let mut reader = FstReader::open_and_read_time_table(cursor).unwrap();
        let header = reader.get_header();
        assert_eq!(header.start_time, 0);
        assert_eq!(header.end_time, 15);
        assert_eq!(header.var_count, 7);
        assert_eq!(header.timescale_exponent, -9);
        assert_eq!(reader.get_time_table(), Some(&[0u64, 5, 10, 15][..]));

        let mut vars = Vec::new();
        let mut scopes = Vec::new();
        let mut up_count = 0usize;
        reader
            .read_hierarchy(|entry| match entry {
                FstHierarchyEntry::Scope {
                    name, component, ..
                } => scopes.push((name, component)),
                FstHierarchyEntry::UpScope => up_count += 1,
                FstHierarchyEntry::Var {
                    tpe,
                    name,
                    length,
                    handle,
                    ..
                } => vars.push((handle.get_index(), name, tpe, length)),
                _ => {}
            })
            .unwrap();

        assert_eq!(
            scopes,
            vec![
                ("top".to_string(), "top_mod".to_string()),
                ("u_sub".to_string(), "sub_mod".to_string())
            ]
        );
        assert_eq!(up_count, 2);
        assert_eq!(
            vars,
            vec![
                (0, "clk".to_string(), FstVarType::Logic, 1),
                (1, "bus_w".to_string(), FstVarType::Wire, 8),
                (2, "tri_n".to_string(), FstVarType::Tri, 1),
                (3, "wide128".to_string(), FstVarType::Logic, 128),
                (4, "pd0".to_string(), FstVarType::Tri0, 1),
                (5, "pu1".to_string(), FstVarType::Tri1, 1),
                (6, "flag".to_string(), FstVarType::Bit, 1),
            ]
        );

        let mut recorded: Vec<(u64, usize, String)> = Vec::new();
        reader
            .read_signals(&FstFilter::all(), |time, handle, val| {
                let text = match val {
                    FstSignalValue::String(bytes) => String::from_utf8_lossy(bytes).into_owned(),
                    FstSignalValue::Real(r) => r.to_string(),
                };
                recorded.push((time, handle.get_index(), text));
                Ok::<(), std::convert::Infallible>(())
            })
            .unwrap();

        assert!(recorded.contains(&(0, 0, "1".to_string())));
        assert!(recorded.contains(&(0, 1, "10zx01xz".to_string())));
        assert!(recorded.contains(&(0, 2, "z".to_string())));
        assert!(recorded.contains(&(0, 3, wide_init.format_bin())));
        assert!(recorded.contains(&(0, 4, "0".to_string())));
        assert!(recorded.contains(&(0, 5, "1".to_string())));
        assert!(recorded.contains(&(0, 6, "0".to_string())));

        assert!(recorded.contains(&(5, 0, "0".to_string())));
        assert!(recorded.contains(&(5, 1, "10100101".to_string())));
        assert!(recorded.contains(&(5, 2, "x".to_string())));
        assert!(recorded.contains(&(10, 3, wide_next.format_bin())));
        assert!(recorded.contains(&(10, 6, "1".to_string())));
    }

    #[test]
    fn fst_deduplication_and_idempotent_finish() {
        let mut design = SimDesign {
            top: "top".to_string(),
            scopes: vec![ScopeInfo {
                id: ScopeId(0),
                name: "top".to_string(),
                full_path: "top".to_string(),
                module: "top".to_string(),
                parent: None,
                children: vec![],
                signals: vec![SignalId(0)],
            }],
            signals: vec![make_signal(0, "a", ScopeId(0), 4, true, false, None)],
            ..SimDesign::default()
        };
        design.signals[0].init = Logic4::zero(4, false);

        let mut sink = FstSink::new(Cursor::new(Vec::<u8>::new()));
        sink.on_header(&design).unwrap();
        sink.on_initial(&[(SignalId(0), Logic4::from_u64(4, false, 0b0101))])
            .unwrap();
        sink.on_time(5).unwrap();
        sink.on_time(5).unwrap();
        sink.on_change(SignalId(0), &Logic4::from_u64(4, false, 0b1010))
            .unwrap();
        sink.on_change(SignalId(0), &Logic4::from_u64(4, false, 0b1010))
            .unwrap();
        sink.on_time(10).unwrap();
        sink.on_change(SignalId(0), &Logic4::from_u64(4, false, 0b1010))
            .unwrap();
        sink.on_finish(15).unwrap();
        sink.on_finish(15).unwrap();

        let mut cursor = sink.into_inner().unwrap();
        cursor.set_position(0);
        let mut reader = FstReader::open_and_read_time_table(cursor).unwrap();
        let mut changes = Vec::new();
        reader
            .read_signals(&FstFilter::all(), |time, _handle, val| {
                let FstSignalValue::String(bytes) = val else {
                    return Ok::<(), std::convert::Infallible>(());
                };
                changes.push((time, String::from_utf8_lossy(bytes).into_owned()));
                Ok::<(), std::convert::Infallible>(())
            })
            .unwrap();

        assert_eq!(
            changes,
            vec![(0, "0101".to_string()), (5, "1010".to_string()),]
        );
    }

    #[test]
    fn fst_rejects_time_decrease_and_oversized_names() {
        let design = sample_design();
        let mut sink = FstSink::new(Cursor::new(Vec::<u8>::new()));
        sink.on_header(&design).unwrap();
        sink.on_time(10).unwrap();
        let err = sink.on_time(5).unwrap_err();
        assert!(matches!(err, SimError::Runtime(_)));

        let long_name = "x".repeat(513);
        let bad_design = SimDesign {
            top: "top".to_string(),
            scopes: vec![ScopeInfo {
                id: ScopeId(0),
                name: "top".to_string(),
                full_path: "top".to_string(),
                module: "top".to_string(),
                parent: None,
                children: vec![],
                signals: vec![SignalId(0)],
            }],
            signals: vec![make_signal(0, &long_name, ScopeId(0), 1, true, false, None)],
            ..SimDesign::default()
        };
        let mut bad_sink = FstSink::new(Cursor::new(Vec::<u8>::new()));
        let name_err = bad_sink.on_header(&bad_design).unwrap_err();
        assert!(matches!(name_err, SimError::Runtime(_)));

        let nul_design = SimDesign {
            top: "top".to_string(),
            scopes: vec![ScopeInfo {
                id: ScopeId(0),
                name: "top\0bad".to_string(),
                full_path: "top".to_string(),
                module: "top".to_string(),
                parent: None,
                children: vec![],
                signals: vec![],
            }],
            ..SimDesign::default()
        };
        let mut nul_sink = FstSink::new(Cursor::new(Vec::<u8>::new()));
        assert!(matches!(
            nul_sink.on_header(&nul_design).unwrap_err(),
            SimError::Runtime(_)
        ));

        let cycle_design = SimDesign {
            top: "top".to_string(),
            scopes: vec![ScopeInfo {
                id: ScopeId(0),
                name: "top".to_string(),
                full_path: "top".to_string(),
                module: "top".to_string(),
                parent: None,
                children: vec![ScopeId(0)],
                signals: vec![],
            }],
            ..SimDesign::default()
        };
        let mut cycle_sink = FstSink::new(Cursor::new(Vec::<u8>::new()));
        assert!(matches!(
            cycle_sink.on_header(&cycle_design).unwrap_err(),
            SimError::Runtime(_)
        ));
    }

    #[test]
    fn fst_t0_only_values_preserved_when_finished_at_positive_end_time() {
        let mut design = SimDesign {
            top: "top".to_string(),
            scopes: vec![ScopeInfo {
                id: ScopeId(0),
                name: "top".to_string(),
                full_path: "top".to_string(),
                module: "top".to_string(),
                parent: None,
                children: vec![],
                signals: vec![SignalId(0)],
            }],
            signals: vec![make_signal(
                0,
                "legacy_wire",
                ScopeId(0),
                4,
                true,
                true,
                None,
            )],
            ..SimDesign::default()
        };
        design.signals[0].init = Logic4::all_z(4, false);

        let mut sink = FstSink::new(Cursor::new(Vec::<u8>::new()));
        sink.on_header(&design).unwrap();
        // Duplicate on_header is a no-op.
        sink.on_header(&design).unwrap();
        sink.on_initial(&[(SignalId(0), Logic4::parse_sv_literal("4'b1010").unwrap())])
            .unwrap();
        sink.on_finish(20).unwrap();

        let mut cursor = sink.into_inner().unwrap();
        cursor.set_position(0);
        let mut reader = FstReader::open_and_read_time_table(cursor).unwrap();
        assert_eq!(reader.get_header().end_time, 20);

        let mut var_type = None;
        reader
            .read_hierarchy(|entry| {
                if let FstHierarchyEntry::Var { tpe, .. } = entry {
                    var_type = Some(tpe);
                }
            })
            .unwrap();
        assert_eq!(var_type, Some(FstVarType::Wire));

        let mut recorded = Vec::new();
        reader
            .read_signals(&FstFilter::all(), |time, _handle, val| {
                if let FstSignalValue::String(bytes) = val {
                    recorded.push((time, String::from_utf8_lossy(bytes).into_owned()));
                }
                Ok::<(), std::convert::Infallible>(())
            })
            .unwrap();
        assert_eq!(recorded, vec![(0, "1010".to_string())]);
    }

    #[test]
    fn fst_drop_finalizes_active_stream_and_uninitialized_finish_errors() {
        use std::io::{Seek, SeekFrom, Write};
        use std::sync::{Arc, Mutex};

        #[derive(Clone)]
        struct SharedCursor(Arc<Mutex<Cursor<Vec<u8>>>>);

        impl Write for SharedCursor {
            fn write(&mut self, buf: &[u8]) -> std::io::Result<usize> {
                self.0
                    .lock()
                    .map_err(|_| std::io::Error::other("poisoned"))?
                    .write(buf)
            }

            fn flush(&mut self) -> std::io::Result<()> {
                self.0
                    .lock()
                    .map_err(|_| std::io::Error::other("poisoned"))?
                    .flush()
            }
        }

        impl Seek for SharedCursor {
            fn seek(&mut self, pos: SeekFrom) -> std::io::Result<u64> {
                self.0
                    .lock()
                    .map_err(|_| std::io::Error::other("poisoned"))?
                    .seek(pos)
            }
        }

        let mut uninit = FstSink::new(Cursor::new(Vec::<u8>::new()));
        assert!(matches!(
            uninit.on_finish(0).unwrap_err(),
            SimError::Runtime(_)
        ));

        let buf = Arc::new(Mutex::new(Cursor::new(Vec::<u8>::new())));
        let design = sample_design();
        {
            let mut sink = FstSink::new(SharedCursor(Arc::clone(&buf)));
            sink.on_header(&design).unwrap();
            sink.on_initial(&[(SignalId(0), Logic4::zero(1, false))])
                .unwrap();
            sink.on_time(5).unwrap();
            sink.on_change(SignalId(0), &Logic4::from_bool(true))
                .unwrap();
            // Drop without calling on_finish; Drop should finalize cleanly.
        }

        let raw = buf.lock().unwrap().get_ref().clone();
        let reader = FstReader::open_and_read_time_table(Cursor::new(raw)).unwrap();
        assert_eq!(reader.get_header().end_time, 5);
        assert_eq!(reader.get_header().var_count, 7);
    }

    #[test]
    fn fst_create_flushes_header_before_drop() {
        use std::fs::File;
        use std::io::BufReader;
        use std::sync::atomic::{AtomicU64, Ordering};

        static COUNTER: AtomicU64 = AtomicU64::new(0);

        struct TempFstGuard(std::path::PathBuf);
        impl Drop for TempFstGuard {
            fn drop(&mut self) {
                let _ = std::fs::remove_file(&self.0);
            }
        }

        let id = COUNTER.fetch_add(1, Ordering::Relaxed);
        let path = std::env::temp_dir().join(format!(
            "svrun_fst_flush_before_drop_{}_{}.fst",
            std::process::id(),
            id
        ));
        let _guard = TempFstGuard(path.clone());

        let design = sample_design();
        let mut sink = FstSink::create(&path).unwrap();
        sink.on_header(&design).unwrap();
        sink.on_initial(&[
            (SignalId(0), Logic4::zero(1, false)),
            (SignalId(1), Logic4::parse_sv_literal("8'h3C").unwrap()),
        ])
        .unwrap();
        sink.on_time(5).unwrap();
        sink.on_change(SignalId(0), &Logic4::from_bool(true))
            .unwrap();
        sink.on_change(SignalId(1), &Logic4::parse_sv_literal("8'hA5").unwrap())
            .unwrap();
        sink.on_finish(10).unwrap();

        // Verify the finalized header and signal stream are flushed to disk
        // BEFORE dropping or into_inner()-ing `sink`.
        let file = File::open(&path).unwrap();
        let mut reader = FstReader::open(BufReader::new(file)).unwrap();
        let header = reader.get_header();
        assert!(header.var_count > 0);
        assert_eq!(header.var_count, 7);
        assert_eq!(header.end_time, 10);

        let mut recorded = Vec::new();
        reader
            .read_signals(&FstFilter::all(), |time, handle, val| {
                if let FstSignalValue::String(bytes) = val {
                    recorded.push((
                        time,
                        handle.get_index(),
                        String::from_utf8_lossy(bytes).into_owned(),
                    ));
                }
                Ok::<(), std::convert::Infallible>(())
            })
            .unwrap();
        assert!(recorded.contains(&(0, 0, "0".to_string())));
        assert!(recorded.contains(&(0, 1, "00111100".to_string())));
        assert!(recorded.contains(&(5, 0, "1".to_string())));
        assert!(recorded.contains(&(5, 1, "10100101".to_string())));

        drop(sink);
        let _ = std::fs::remove_file(&path);
    }

    #[test]
    fn fst_preserves_t0_initial_and_delta_changes_when_end_time_is_zero(
    ) -> crate::error::SimResult<()> {
        let design = sample_design();
        let mut sink = FstSink::new(Cursor::new(Vec::new()));
        sink.on_header(&design)?;
        sink.on_initial(&[
            (SignalId(0), Logic4::zero(1, false)),
            (
                SignalId(1),
                Logic4::parse_sv_literal("8'b1010_xz01")
                    .ok_or_else(|| SimError::Runtime("bad literal".to_string()))?,
            ),
        ])?;
        sink.on_time(0)?;
        // t = 0 delta change on SignalId(0) (`0 -> 1`).
        sink.on_change(SignalId(0), &Logic4::from_bool(true))?;
        sink.on_finish(0)?;

        let cursor = sink
            .into_inner()
            .ok_or_else(|| SimError::Runtime("missing FST inner writer".to_string()))?;
        let raw = cursor.into_inner();
        let mut reader = FstReader::open(Cursor::new(raw))
            .map_err(|e| SimError::Runtime(format!("fst reader open failed: {e}")))?;
        let header = reader.get_header();
        assert_eq!(header.start_time, 0);
        assert_eq!(header.end_time, 0);

        let mut recorded = Vec::new();
        reader
            .read_signals(&FstFilter::all(), |time, handle, val| {
                if let FstSignalValue::String(bytes) = val {
                    recorded.push((
                        time,
                        handle.get_index(),
                        String::from_utf8_lossy(bytes).into_owned(),
                    ));
                }
                Ok::<(), std::convert::Infallible>(())
            })
            .map_err(|e| SimError::Runtime(format!("fst read_signals failed: {e}")))?;

        assert!(recorded.contains(&(0, 0, "1".to_string())));
        assert!(recorded.contains(&(0, 1, "1010xz01".to_string())));
        Ok(())
    }

    #[test]
    fn fst_drop_at_t0_without_on_finish_preserves_t0_frame() -> crate::error::SimResult<()> {
        use std::sync::{Arc, Mutex};

        #[derive(Clone, Default)]
        struct SharedCursor(Arc<Mutex<Cursor<Vec<u8>>>>);

        impl std::io::Write for SharedCursor {
            fn write(&mut self, buf: &[u8]) -> std::io::Result<usize> {
                self.0
                    .lock()
                    .map_err(|_| std::io::Error::other("poisoned"))?
                    .write(buf)
            }

            fn flush(&mut self) -> std::io::Result<()> {
                self.0
                    .lock()
                    .map_err(|_| std::io::Error::other("poisoned"))?
                    .flush()
            }
        }

        impl std::io::Seek for SharedCursor {
            fn seek(&mut self, pos: std::io::SeekFrom) -> std::io::Result<u64> {
                self.0
                    .lock()
                    .map_err(|_| std::io::Error::other("poisoned"))?
                    .seek(pos)
            }
        }

        let design = sample_design();
        let buf = SharedCursor::default();
        {
            let mut sink = FstSink::new(buf.clone());
            sink.on_header(&design)?;
            sink.on_initial(&[
                (SignalId(0), Logic4::from_bool(true)),
                (
                    SignalId(1),
                    Logic4::parse_sv_literal("8'b1100_xz10")
                        .ok_or_else(|| SimError::Runtime("bad literal".to_string()))?,
                ),
            ])?;
        }

        let raw = buf
            .0
            .lock()
            .map_err(|_| SimError::Runtime("poisoned".to_string()))?
            .get_ref()
            .clone();
        let mut reader = FstReader::open(Cursor::new(raw))
            .map_err(|e| SimError::Runtime(format!("fst reader open failed: {e}")))?;
        let header = reader.get_header();
        assert_eq!(header.start_time, 0);
        assert_eq!(header.end_time, 0);

        let mut recorded = Vec::new();
        reader
            .read_signals(&FstFilter::all(), |time, handle, val| {
                if let FstSignalValue::String(bytes) = val {
                    recorded.push((
                        time,
                        handle.get_index(),
                        String::from_utf8_lossy(bytes).into_owned(),
                    ));
                }
                Ok::<(), std::convert::Infallible>(())
            })
            .map_err(|e| SimError::Runtime(format!("fst read_signals failed: {e}")))?;

        assert!(recorded.contains(&(0, 0, "1".to_string())));
        assert!(recorded.contains(&(0, 1, "1100xz10".to_string())));
        Ok(())
    }

    #[test]
    fn fst_lifecycle_into_inner_post_finish_errors_and_nonzero_offset(
    ) -> crate::error::SimResult<()> {
        let mut design = sample_design();

        // Header state -> Some(writer)
        let hdr_sink = FstSink::new(Cursor::new(Vec::<u8>::new()));
        assert!(hdr_sink.into_inner().is_some());

        // Body state -> None
        let mut body_sink = FstSink::new(Cursor::new(Vec::<u8>::new()));
        body_sink.on_header(&design)?;
        assert!(body_sink.into_inner().is_none());

        // Exact 512-byte name succeeds; 513-byte name poisons state -> Invalid -> None
        design.signals[0].name = "a".repeat(512);
        let mut ok_512 = FstSink::new(Cursor::new(Vec::<u8>::new()));
        ok_512.on_header(&design)?;
        ok_512.on_finish(0)?;
        assert!(ok_512.into_inner().is_some());

        design.signals[0].name = "a".repeat(513);
        let mut bad_513 = FstSink::new(Cursor::new(Vec::<u8>::new()));
        assert!(matches!(
            bad_513.on_header(&design),
            Err(SimError::Runtime(_))
        ));
        assert!(bad_513.into_inner().is_none());

        // Post-finish on_time / on_change return SimError::Runtime
        let clean = sample_design();
        let mut fin_sink = FstSink::new(Cursor::new(Vec::<u8>::new()));
        fin_sink.on_header(&clean)?;
        fin_sink.on_finish(0)?;
        assert!(matches!(fin_sink.on_time(1), Err(SimError::Runtime(_))));
        assert!(matches!(
            fin_sink.on_change(SignalId(0), &Logic4::zero(1, false)),
            Err(SimError::Runtime(_))
        ));

        // Non-zero initial stream offset returns SimError::Runtime instead of panicking in fst-writer
        let mut cur = Cursor::new(vec![0xAAu8; 16]);
        cur.set_position(16);
        let mut offset_sink = FstSink::new(cur);
        assert!(matches!(
            offset_sink.on_header(&clean),
            Err(SimError::Runtime(_))
        ));
        assert!(offset_sink.into_inner().is_none());
        Ok(())
    }
}

#[cfg(test)]
mod attribution_tests {
    use super::*;
    use crate::ir::{BranchKind, ProcessId, SignalId, SourceLoc, StmtId};

    #[test]
    fn attribution_sink_opt_in_and_tee_forwarding() {
        assert!(!NullSink.wants_attribution());
        let mem_default = MemoryTraceSink::default();
        assert!(!mem_default.wants_attribution());

        let mut mem_attr = MemoryTraceSink::with_attribution(true);
        assert!(mem_attr.wants_attribution());

        let shared = SharedMemorySink::with_attribution(true);
        assert!(shared.wants_attribution());
        assert_eq!(shared.attribution_count(), 0);

        let mut tee = TeeSink::new(Box::new(NullSink), Box::new(shared.clone()));
        assert!(tee.wants_attribution());

        let sample = WriteAttribution {
            time: 10,
            delta: 1,
            signal: SignalId(2),
            process: ProcessId(0),
            stmt_id: Some(StmtId(3)),
            loc: Some(SourceLoc {
                file: 1,
                line: 14,
                column: 9,
                expansion: None,
            }),
            branches: vec![BranchDecision {
                loc: SourceLoc {
                    file: 1,
                    line: 13,
                    column: 13,
                    expansion: None,
                },
                kind: BranchKind::If,
                condition: "en".to_string(),
                evaluated: "1'b1".to_string(),
                taken: true,
            }],
        };

        mem_attr.on_write_attribution(&sample);
        tee.on_write_attribution(&sample);

        assert_eq!(mem_attr.attributions, vec![sample.clone()]);
        assert_eq!(shared.attribution_count(), 1);
        assert_eq!(shared.attributions_snapshot(), vec![sample]);

        shared.set_attribution(false);
        assert!(!shared.wants_attribution());
        assert!(!tee.wants_attribution());
    }
}
