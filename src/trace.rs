//! Pluggable waveform trace sinks (`TraceSink`), VCD writer, and in-memory live recorder.
//!
//! This module depends **only** on [`crate::error`], [`crate::ir`], and [`crate::value`]
//! (zero dependency on `svlang`), making it directly extractable to a standalone
//! `svrun-wave` crate and directly connectable to a live GUI ring buffer (such as
//! a future `svrun-studio` app or PulseWave Studio).

use std::io::Write;

use crate::error::SimResult;
use crate::ir::{ScopeId, SignalId, SimDesign};
use crate::value::Logic4;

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
    /// Recorded signal change events in chronological order.
    pub events: Vec<TraceEvent>,
    /// Final simulation timestamp seen in [`TraceSink::on_finish`].
    pub end_time: u64,
}

impl TraceSink for MemoryTraceSink {
    fn on_header(&mut self, _design: &SimDesign) -> SimResult<()> {
        Ok(())
    }

    fn on_initial(&mut self, values: &[(SignalId, Logic4)]) -> SimResult<()> {
        for (sig, val) in values {
            self.events.push(TraceEvent {
                time: 0,
                signal: *sig,
                value: val.clone(),
            });
        }
        Ok(())
    }

    fn on_time(&mut self, time: u64) -> SimResult<()> {
        self.current_time = time;
        Ok(())
    }

    fn on_change(&mut self, signal: SignalId, value: &Logic4) -> SimResult<()> {
        self.events.push(TraceEvent {
            time: self.current_time,
            signal,
            value: value.clone(),
        });
        Ok(())
    }

    fn on_finish(&mut self, end_time: u64) -> SimResult<()> {
        self.end_time = end_time;
        Ok(())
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
