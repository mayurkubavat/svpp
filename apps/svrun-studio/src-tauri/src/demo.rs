//! Built-in runnable SystemVerilog demo designs and source-file loaders for `svrun-studio`.
//!
//! When `SVRun Studio.app` launches with no CLI arguments, it immediately compiles and simulates
//! an IEEE 1800-2023 SystemVerilog design via [`svrun::Simulator`], populates a live
//! [`svrun_wavedb::WaveDb`] with full `file:line` attribution, and focuses the studio on an
//! authentic diagnostic scenario so the user can explore waveforms, causal cones, schematics,
//! and AI steering right away.

use std::collections::BTreeMap;
use std::path::{Path, PathBuf};
use std::sync::mpsc::{self, Sender};
use std::thread::{self, JoinHandle};

use svrun::{DebugSession, Logic4, SimOptions, Simulator, StopReason, WhatIfReport};
use svrun_wavedb::WaveDb;

/// Identifier for a built-in runnable demo design.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum DemoKind {
    /// Two-stage valid/data pipeline with an uninitialized register causing X-propagation.
    XOriginPipeline,
    /// Synchronous 4-bit counter with enable and clear.
    SyncCounter,
    /// Multi-driver tri-state bus with `bufif1` arbitration and contention.
    TristateBus,
}

impl DemoKind {
    /// Stable wire key used by CLI `--demo`, Tauri commands, and UI dropdowns.
    #[must_use]
    pub const fn key(self) -> &'static str {
        match self {
            Self::XOriginPipeline => "x-origin",
            Self::SyncCounter => "counter",
            Self::TristateBus => "tristate",
        }
    }

    /// Parses a demo wire key (`"x-origin"`, `"counter"`, or `"tristate"`).
    pub fn from_key(raw: &str) -> Result<Self, String> {
        match raw.trim().to_ascii_lowercase().as_str() {
            "x-origin" | "x_origin" | "xorigin" => Ok(Self::XOriginPipeline),
            "counter" | "sync-counter" | "sync_counter" => Ok(Self::SyncCounter),
            "tristate" | "tristate-bus" | "tristate_bus" => Ok(Self::TristateBus),
            other => Err(format!(
                "unknown demo '{other}' (expected x-origin, counter, or tristate)"
            )),
        }
    }

    /// Human-readable label for toolbar dropdowns and buttons.
    #[must_use]
    pub const fn label(self) -> &'static str {
        match self {
            Self::XOriginPipeline => "X-Origin Pipeline Bug",
            Self::SyncCounter => "4-bit Sync Counter",
            Self::TristateBus => "Tri-State Bus",
        }
    }

    /// Virtual filename registered in `svrun::ir::SimDesign::files` and `WaveDb`.
    #[must_use]
    pub const fn file_name(self) -> &'static str {
        match self {
            Self::XOriginPipeline => "demo/x_origin_pipe.sv",
            Self::SyncCounter => "demo/sync_counter.sv",
            Self::TristateBus => "demo/tristate_bus.sv",
        }
    }

    /// SystemVerilog source text for the demo.
    #[must_use]
    pub const fn source(self) -> &'static str {
        match self {
            Self::XOriginPipeline => X_ORIGIN_PIPE_SV,
            Self::SyncCounter => SYNC_COUNTER_SV,
            Self::TristateBus => TRISTATE_BUS_SV,
        }
    }

    /// Default simulation end time in ticks.
    #[must_use]
    pub const fn max_time(self) -> u64 {
        match self {
            Self::XOriginPipeline => 140,
            Self::SyncCounter => 160,
            Self::TristateBus => 120,
        }
    }

    /// All built-in demos in toolbar display order.
    pub const ALL: [Self; 3] = [Self::XOriginPipeline, Self::SyncCounter, Self::TristateBus];
}

const X_ORIGIN_PIPE_SV: &str = "\
module x_origin_pipe;
  logic clk = 0;
  logic rst_n = 0;
  logic valid_in = 0;
  logic [7:0] data_in = 8'h00;
  logic [7:0] stage1_q;       // BUG: not cleared during rst_n == 0
  logic [7:0] stage2_q = 8'h00;
  logic valid_s1 = 0;
  logic valid_out = 0;
  logic [7:0] data_out = 8'h00;

  always #5 clk = ~clk;

  always_ff @(posedge clk) begin
    if (!rst_n) begin
      valid_s1 <= 1'b0;
      // Intentional DV bug: stage1_q omitted from reset branch!
    end else begin
      valid_s1 <= valid_in;
      if (valid_in) begin
        stage1_q <= data_in ^ 8'h5a;
      end
    end
  end

  always_ff @(posedge clk) begin
    if (!rst_n) begin
      valid_out <= 1'b0;
      stage2_q  <= 8'h00;
      data_out  <= 8'h00;
    end else begin
      valid_out <= valid_s1;
      stage2_q  <= stage1_q + 8'h01;
      data_out  <= stage2_q;
    end
  end

  initial begin
    #12 rst_n = 1'b1;
    #20 valid_in = 1'b1; data_in = 8'h12;
    #10 data_in = 8'h34;
    #10 valid_in = 1'b0;
    #20 valid_in = 1'b1; data_in = 8'ha5;
    #10 data_in = 8'hff;
    #10 valid_in = 1'b0;
    #40 $display(\"done data_out=%h\", data_out);
    $finish;
  end
endmodule
";

const SYNC_COUNTER_SV: &str = "\
module sync_counter;
  logic clk = 0;
  logic rst_n = 0;
  logic en = 0;
  logic [3:0] count = 4'h0;
  logic wrap = 0;

  always #5 clk = ~clk;

  always_ff @(posedge clk) begin
    if (!rst_n) begin
      count <= 4'h0;
      wrap  <= 1'b0;
    end else if (en) begin
      count <= count + 4'd1;
      wrap  <= (count == 4'h7);
    end else begin
      wrap  <= 1'b0;
    end
  end

  initial begin
    #12 rst_n = 1'b1;
    #10 en = 1'b1;
    #90 en = 1'b0;
    #20 en = 1'b1;
    #30 $finish;
  end
endmodule
";

const TRISTATE_BUS_SV: &str = "\
module tristate_bus;
  logic clk = 0;
  logic drv_a = 0;
  logic drv_b = 0;
  logic [3:0] data_a = 4'h5;
  logic [3:0] data_b = 4'ha;
  tri   [3:0] bus;
  logic [3:0] sampled = 4'h0;

  always #5 clk = ~clk;

  assign bus = drv_a ? data_a : 4'bzzzz;
  assign bus = drv_b ? data_b : 4'bzzzz;

  always_ff @(posedge clk) begin
    sampled <= bus;
  end

  initial begin
    #12 drv_a = 1'b1;
    #20 drv_a = 1'b0;
    #10 drv_b = 1'b1;
    #20 drv_a = 1'b1; // Intentional bus contention!
    #20 drv_b = 1'b0;
    #20 $finish;
  end
endmodule
";

/// Loaded design/waveform bundle held in memory by `svrun-studio`.
#[derive(Clone, Debug)]
pub struct LoadedWorkspace {
    /// Display title shown in the window header and status bar.
    pub title: String,
    /// Optional demo identifier when loaded from a built-in demo.
    pub demo_key: Option<String>,
    /// Optional filesystem origin path (when loaded from disk).
    pub source_path: Option<PathBuf>,
    /// Loaded planar 4-state waveform database (with attribution when simulated live).
    pub db: WaveDb,
    /// Captured simulation `$display` / `$strobe` log (empty for raw VCD/FST loads).
    pub sim_stdout: String,
    /// Map of source filename -> full RTL text for `file:line` source preview.
    pub source_texts: BTreeMap<String, String>,
    /// Optional suggested focus signal and timestamp for immediate inspection.
    pub initial_focus: Option<(String, u64)>,
}

/// Origin configuration allowing [`crate::controller::StudioController`] to reset or spin up
/// zero-side-effect scratch simulators for counterfactual `what_if` probes.
#[derive(Clone, Debug, PartialEq, Eq)]
pub enum SimOrigin {
    /// Built-in runnable SystemVerilog demo.
    Demo(DemoKind),
    /// Disk `.sv` / `.v` / `.svh` source file with configured simulation end time.
    File {
        /// Source file path on disk.
        path: PathBuf,
        /// Default simulation end time in ticks.
        max_time: u64,
    },
}

impl SimOrigin {
    /// Compiles a fresh [`Simulator`] at `t=0` with trace indexing and attribution enabled.
    pub fn build_simulator(&self) -> Result<Simulator, String> {
        match self {
            Self::Demo(kind) => {
                let opts =
                    SimOptions::from_source(kind.file_name(), kind.source(), kind.max_time())
                        .with_trace_index(true);
                Simulator::from_options(&opts).map_err(|e| e.to_string())
            }
            Self::File { path, max_time } => {
                let opts = SimOptions {
                    max_time: *max_time,
                    ..SimOptions::default()
                }
                .with_file(path)
                .with_trace_index(true);
                Simulator::from_options(&opts).map_err(|e| e.to_string())
            }
        }
    }

    /// Configured default simulation end time in ticks.
    #[must_use]
    pub const fn max_time(&self) -> u64 {
        match self {
            Self::Demo(kind) => kind.max_time(),
            Self::File { max_time, .. } => *max_time,
        }
    }
}

/// Snapshot of live simulator counters returned by [`LiveSimHandle`].
#[derive(Clone, Debug, PartialEq, Eq)]
pub struct LiveSimStatus {
    /// Current simulation timestamp in ticks.
    pub time: u64,
    /// Total delta cycles executed.
    pub delta_count: u64,
    /// Active execution backend name.
    pub backend: String,
    /// True if interactive force/deposit modified live state.
    pub under_ai: bool,
    /// Number of signals currently forced.
    pub forced_count: usize,
    /// Most recent stop reason.
    pub stop_reason: StopReason,
    /// True when the simulation reached `$finish` or drained all events.
    pub finished: bool,
}

/// Snapshot returned after an interactive simulation step/reset/run command.
#[derive(Clone, Debug)]
pub struct LiveSimStepOutput {
    /// Updated planar 4-state `WaveDb`.
    pub db: WaveDb,
    /// Captured simulation `$display` / `$strobe` stdout.
    pub stdout: String,
    /// Updated live simulator counters.
    pub status: LiveSimStatus,
}

enum SimActorCmd {
    Reset {
        reply: Sender<Result<LiveSimStepOutput, String>>,
    },
    StepDelta {
        reply: Sender<Result<LiveSimStepOutput, String>>,
    },
    StepTime {
        reply: Sender<Result<LiveSimStepOutput, String>>,
    },
    RunTicks {
        ticks: u64,
        reply: Sender<Result<LiveSimStepOutput, String>>,
    },
    RunToEnd {
        max_time: u64,
        reply: Sender<Result<LiveSimStepOutput, String>>,
    },
    WhatIf {
        forces: Vec<(String, Logic4)>,
        ticks: u64,
        at_time: Option<u64>,
        fallback_time: u64,
        reply: Sender<Result<(WhatIfReport, Option<u64>), String>>,
    },
}

/// Safe `Send` actor handle owning a live [`svrun::Simulator`] on a dedicated background thread.
///
/// Because [`svrun::Simulator`] contains non-`Send` trait objects (`TraceSink`, `ExecutionBackend`,
/// `PhaseHook`), confining the simulator to its own OS thread keeps `StudioController: Send` with
/// `#![forbid(unsafe_code)]`.
pub struct LiveSimHandle {
    origin: SimOrigin,
    tx: Option<Sender<SimActorCmd>>,
    handle: Option<JoinHandle<()>>,
    last_status: LiveSimStatus,
}

impl std::fmt::Debug for LiveSimHandle {
    fn fmt(&self, f: &mut std::fmt::Formatter<'_>) -> std::fmt::Result {
        f.debug_struct("LiveSimHandle")
            .field("origin", &self.origin)
            .field("last_status", &self.last_status)
            .finish_non_exhaustive()
    }
}

impl LiveSimHandle {
    /// Spawns a live simulator actor for `origin`, runs it up to `origin.max_time()`, and returns
    /// the handle plus initial `WaveDb` and stdout.
    pub fn spawn_and_run(origin: SimOrigin) -> Result<(Self, LiveSimStepOutput), String> {
        let (tx, rx) = mpsc::channel::<SimActorCmd>();
        let (init_tx, init_rx) = mpsc::channel::<Result<LiveSimStepOutput, String>>();
        let thread_origin = origin.clone();

        let handle = thread::Builder::new()
            .name("svrun-studio-sim".to_string())
            .spawn(move || {
                let mut sim = match thread_origin.build_simulator() {
                    Ok(s) => s,
                    Err(e) => {
                        let _ = init_tx.send(Err(e));
                        return;
                    }
                };
                let initial_reason = match sim.run(thread_origin.max_time()) {
                    Ok(out) => out.stop_reason,
                    Err(e) => {
                        let _ = init_tx.send(Err(e.to_string()));
                        return;
                    }
                };
                let mut finished =
                    matches!(initial_reason, StopReason::Finished | StopReason::NoEvents);
                let _ = init_tx.send(Ok(snapshot_sim(&sim, initial_reason, finished)));

                for msg in rx {
                    match msg {
                        SimActorCmd::Reset { reply } => {
                            let res = thread_origin.build_simulator().map(|fresh| {
                                sim = fresh;
                                finished = false;
                                snapshot_sim(&sim, StopReason::StepComplete, false)
                            });
                            let _ = reply.send(res);
                        }
                        SimActorCmd::StepDelta { reply } => {
                            let res = sim.step_delta().map_err(|e| e.to_string()).map(|r| {
                                finished = matches!(r, StopReason::Finished | StopReason::NoEvents);
                                snapshot_sim(&sim, r, finished)
                            });
                            let _ = reply.send(res);
                        }
                        SimActorCmd::StepTime { reply } => {
                            let res = sim.step_time().map_err(|e| e.to_string()).map(|r| {
                                finished = matches!(r, StopReason::Finished | StopReason::NoEvents);
                                snapshot_sim(&sim, r, finished)
                            });
                            let _ = reply.send(res);
                        }
                        SimActorCmd::RunTicks { ticks, reply } => {
                            let target = sim.status().time.saturating_add(ticks.max(1));
                            let res = sim.run_until(target).map_err(|e| e.to_string()).map(|r| {
                                finished = matches!(r, StopReason::Finished | StopReason::NoEvents);
                                snapshot_sim(&sim, r, finished)
                            });
                            let _ = reply.send(res);
                        }
                        SimActorCmd::RunToEnd { max_time, reply } => {
                            let target = max_time.max(sim.status().time.saturating_add(50));
                            let res = sim.run_until(target).map_err(|e| e.to_string()).map(|r| {
                                finished = matches!(r, StopReason::Finished | StopReason::NoEvents);
                                snapshot_sim(&sim, r, finished)
                            });
                            let _ = reply.send(res);
                        }
                        SimActorCmd::WhatIf {
                            forces,
                            ticks,
                            at_time,
                            fallback_time,
                            reply,
                        } => {
                            let res = run_actor_what_if(
                                &mut sim,
                                &thread_origin,
                                finished,
                                &forces,
                                ticks,
                                at_time,
                                fallback_time,
                            );
                            let _ = reply.send(res);
                        }
                    }
                }
            })
            .map_err(|e| format!("failed to spawn simulator thread: {e}"))?;

        let initial = init_rx
            .recv()
            .map_err(|_| "simulator thread exited during startup".to_string())??;
        let last_status = initial.status.clone();
        Ok((
            Self {
                origin,
                tx: Some(tx),
                handle: Some(handle),
                last_status,
            },
            initial,
        ))
    }

    /// Returns the configured [`SimOrigin`].
    #[must_use]
    pub const fn origin(&self) -> &SimOrigin {
        &self.origin
    }

    /// Returns the most recently observed [`LiveSimStatus`].
    #[must_use]
    pub const fn status(&self) -> &LiveSimStatus {
        &self.last_status
    }

    /// Resets the live simulator back to `t=0`.
    pub fn reset(&mut self) -> Result<LiveSimStepOutput, String> {
        let out = self.call(|reply| SimActorCmd::Reset { reply })?;
        self.last_status = out.status.clone();
        Ok(out)
    }

    /// Advances the live simulator by one IEEE 1800 delta cycle.
    pub fn step_delta(&mut self) -> Result<LiveSimStepOutput, String> {
        let out = self.call(|reply| SimActorCmd::StepDelta { reply })?;
        self.last_status = out.status.clone();
        Ok(out)
    }

    /// Advances the live simulator through the next simulation timestamp.
    pub fn step_time(&mut self) -> Result<LiveSimStepOutput, String> {
        let out = self.call(|reply| SimActorCmd::StepTime { reply })?;
        self.last_status = out.status.clone();
        Ok(out)
    }

    /// Advances the live simulator by `ticks` ticks.
    pub fn run_ticks(&mut self, ticks: u64) -> Result<LiveSimStepOutput, String> {
        let out = self.call(|reply| SimActorCmd::RunTicks { ticks, reply })?;
        self.last_status = out.status.clone();
        Ok(out)
    }

    /// Runs the live simulator until `$finish`, empty event queue, or `max_time`.
    pub fn run_to_end(&mut self, max_time: u64) -> Result<LiveSimStepOutput, String> {
        let out = self.call(|reply| SimActorCmd::RunToEnd { max_time, reply })?;
        self.last_status = out.status.clone();
        Ok(out)
    }

    /// Runs a zero-side-effect counterfactual `what_if` probe on the live simulator (or on a
    /// fresh scratch replay if `at_time` is specified or the live simulator already finished).
    pub fn what_if(
        &self,
        forces: Vec<(String, Logic4)>,
        ticks: u64,
        at_time: Option<u64>,
        fallback_time: u64,
    ) -> Result<(WhatIfReport, Option<u64>), String> {
        self.call(|reply| SimActorCmd::WhatIf {
            forces,
            ticks,
            at_time,
            fallback_time,
            reply,
        })
    }

    fn call<T>(
        &self,
        make_msg: impl FnOnce(Sender<Result<T, String>>) -> SimActorCmd,
    ) -> Result<T, String> {
        let tx = self
            .tx
            .as_ref()
            .ok_or_else(|| "simulator actor has stopped".to_string())?;
        let (reply_tx, reply_rx) = mpsc::channel();
        tx.send(make_msg(reply_tx))
            .map_err(|_| "simulator actor channel closed".to_string())?;
        reply_rx
            .recv()
            .map_err(|_| "simulator actor failed to reply".to_string())?
    }
}

impl Drop for LiveSimHandle {
    fn drop(&mut self) {
        self.tx.take();
        if let Some(h) = self.handle.take() {
            let _ = h.join();
        }
    }
}

fn snapshot_sim(sim: &Simulator, stop_reason: StopReason, finished: bool) -> LiveSimStepOutput {
    let st = sim.status();
    LiveSimStepOutput {
        db: sim.wavedb(),
        stdout: sim.stdout().to_string(),
        status: LiveSimStatus {
            time: st.time,
            delta_count: st.delta_count,
            backend: st.backend.to_string(),
            under_ai: st.under_ai,
            forced_count: st.forced_count,
            stop_reason,
            finished,
        },
    }
}

fn run_actor_what_if(
    live_sim: &mut Simulator,
    origin: &SimOrigin,
    finished: bool,
    forces: &[(String, Logic4)],
    ticks: u64,
    at_time: Option<u64>,
    fallback_time: u64,
) -> Result<(WhatIfReport, Option<u64>), String> {
    if at_time.is_none() && !finished {
        let mut resolved = Vec::with_capacity(forces.len());
        for (path, lit) in forces {
            let sig = live_sim.resolve_signal(path).map_err(|e| e.to_string())?;
            resolved.push((sig, lit.clone()));
        }
        let rep = live_sim
            .what_if(&resolved, ticks)
            .map_err(|e| e.to_string())?;
        Ok((rep, None))
    } else {
        let probe_t = at_time.unwrap_or(fallback_time);
        let mut scratch = origin.build_simulator()?;
        if probe_t > 0 {
            let _ = scratch.run_until(probe_t).map_err(|e| e.to_string())?;
        }
        let mut resolved = Vec::with_capacity(forces.len());
        for (path, lit) in forces {
            let sig = scratch.resolve_signal(path).map_err(|e| e.to_string())?;
            resolved.push((sig, lit.clone()));
        }
        let rep = scratch
            .what_if(&resolved, ticks)
            .map_err(|e| e.to_string())?;
        Ok((rep, Some(probe_t)))
    }
}

/// Compiles and simulates a built-in [`DemoKind`] live through `svrun`, returning both the
/// [`LoadedWorkspace`] and the safe [`LiveSimHandle`] actor.
pub fn load_demo_with_sim(kind: DemoKind) -> Result<(LoadedWorkspace, LiveSimHandle), String> {
    let origin = SimOrigin::Demo(kind);
    let (handle, initial) = LiveSimHandle::spawn_and_run(origin)?;

    let mut source_texts = BTreeMap::new();
    source_texts.insert(kind.file_name().to_string(), kind.source().to_string());

    let initial_focus = match kind {
        DemoKind::XOriginPipeline => Some(("x_origin_pipe.data_out".to_string(), 35)),
        DemoKind::SyncCounter => Some(("sync_counter.count".to_string(), 55)),
        DemoKind::TristateBus => Some(("tristate_bus.sampled".to_string(), 75)),
    };

    let ws = LoadedWorkspace {
        title: format!("Demo: {}", kind.label()),
        demo_key: Some(kind.key().to_string()),
        source_path: None,
        db: initial.db,
        sim_stdout: initial.stdout,
        source_texts,
        initial_focus,
    };
    Ok((ws, handle))
}

/// Compiles and simulates a built-in [`DemoKind`] live through `svrun`.
pub fn load_demo(kind: DemoKind) -> Result<LoadedWorkspace, String> {
    let (ws, _handle) = load_demo_with_sim(kind)?;
    Ok(ws)
}

/// Loads a `.sv`, `.v`, `.vcd`, or `.fst` file from disk, also retaining a [`LiveSimHandle`]
/// when the input is SystemVerilog RTL.
pub fn load_path_with_sim(
    path: &Path,
    max_time: u64,
) -> Result<(LoadedWorkspace, Option<LiveSimHandle>), String> {
    let ext = path
        .extension()
        .and_then(|s| s.to_str())
        .map(str::to_ascii_lowercase)
        .unwrap_or_default();

    let title = path
        .file_name()
        .and_then(|s| s.to_str())
        .unwrap_or("trace")
        .to_string();

    match ext.as_str() {
        "vcd" => {
            let db = WaveDb::from_vcd_file(path).map_err(|e| e.to_string())?;
            Ok((
                LoadedWorkspace {
                    title: format!("VCD: {title}"),
                    demo_key: None,
                    source_path: Some(path.to_path_buf()),
                    db,
                    sim_stdout: String::new(),
                    source_texts: BTreeMap::new(),
                    initial_focus: None,
                },
                None,
            ))
        }
        "fst" => {
            #[cfg(feature = "fst")]
            {
                let db = WaveDb::from_fst_file(path).map_err(|e| e.to_string())?;
                Ok((
                    LoadedWorkspace {
                        title: format!("FST: {title}"),
                        demo_key: None,
                        source_path: Some(path.to_path_buf()),
                        db,
                        sim_stdout: String::new(),
                        source_texts: BTreeMap::new(),
                        initial_focus: None,
                    },
                    None,
                ))
            }
            #[cfg(not(feature = "fst"))]
            {
                let _ = max_time;
                Err("FST support requires building svrun-studio with `--features fst`".to_string())
            }
        }
        "sv" | "v" | "svh" => {
            let text = std::fs::read_to_string(path)
                .map_err(|e| format!("failed to read {}: {e}", path.display()))?;
            let origin = SimOrigin::File {
                path: path.to_path_buf(),
                max_time,
            };
            let (handle, initial) = LiveSimHandle::spawn_and_run(origin)?;
            let mut source_texts = BTreeMap::new();
            source_texts.insert(path.display().to_string(), text);
            Ok((
                LoadedWorkspace {
                    title: format!("SV: {title}"),
                    demo_key: None,
                    source_path: Some(path.to_path_buf()),
                    db: initial.db,
                    sim_stdout: initial.stdout,
                    source_texts,
                    initial_focus: None,
                },
                Some(handle),
            ))
        }
        _ => Err(format!(
            "unsupported file extension '.{ext}' (expected .sv, .v, .vcd, or .fst)"
        )),
    }
}

/// Loads a `.sv`, `.v`, `.vcd`, or `.fst` file from disk into a [`LoadedWorkspace`].
pub fn load_path(path: &Path, max_time: u64) -> Result<LoadedWorkspace, String> {
    let (ws, _handle) = load_path_with_sim(path, max_time)?;
    Ok(ws)
}
