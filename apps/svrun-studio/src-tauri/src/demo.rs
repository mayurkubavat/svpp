//! Built-in runnable SystemVerilog demo designs and source-file loaders for `svrun-studio`.
//!
//! When `SVRun Studio.app` launches with no CLI arguments, it immediately compiles and simulates
//! an IEEE 1800-2023 SystemVerilog design via [`svrun::Simulator`], populates a live
//! [`svrun_wavedb::WaveDb`] with full `file:line` attribution, and focuses the studio on an
//! authentic diagnostic scenario so the user can explore waveforms, causal cones, schematics,
//! and AI steering right away.

use std::collections::BTreeMap;
use std::path::{Path, PathBuf};

use svrun::{SimOptions, Simulator};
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

/// Compiles and simulates a built-in [`DemoKind`] live through `svrun`.
pub fn load_demo(kind: DemoKind) -> Result<LoadedWorkspace, String> {
    let opts = SimOptions::from_source(kind.file_name(), kind.source(), kind.max_time())
        .with_trace_index(true);
    let mut sim = Simulator::from_options(&opts).map_err(|e| e.to_string())?;
    let out = sim.run(kind.max_time()).map_err(|e| e.to_string())?;
    let db = sim.wavedb();

    let mut source_texts = BTreeMap::new();
    source_texts.insert(kind.file_name().to_string(), kind.source().to_string());

    let initial_focus = match kind {
        DemoKind::XOriginPipeline => Some(("x_origin_pipe.data_out".to_string(), 35)),
        DemoKind::SyncCounter => Some(("sync_counter.count".to_string(), 55)),
        DemoKind::TristateBus => Some(("tristate_bus.sampled".to_string(), 75)),
    };

    Ok(LoadedWorkspace {
        title: format!("Demo: {}", kind.label()),
        demo_key: Some(kind.key().to_string()),
        source_path: None,
        db,
        sim_stdout: out.stdout,
        source_texts,
        initial_focus,
    })
}

/// Loads a `.sv`, `.v`, `.vcd`, or `.fst` file from disk into a [`LoadedWorkspace`].
pub fn load_path(path: &Path, max_time: u64) -> Result<LoadedWorkspace, String> {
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
            Ok(LoadedWorkspace {
                title: format!("VCD: {title}"),
                demo_key: None,
                source_path: Some(path.to_path_buf()),
                db,
                sim_stdout: String::new(),
                source_texts: BTreeMap::new(),
                initial_focus: None,
            })
        }
        "fst" => {
            #[cfg(feature = "fst")]
            {
                let db = WaveDb::from_fst_file(path).map_err(|e| e.to_string())?;
                Ok(LoadedWorkspace {
                    title: format!("FST: {title}"),
                    demo_key: None,
                    source_path: Some(path.to_path_buf()),
                    db,
                    sim_stdout: String::new(),
                    source_texts: BTreeMap::new(),
                    initial_focus: None,
                })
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
            let opts = SimOptions {
                max_time,
                ..SimOptions::default()
            }
            .with_file(path)
            .with_trace_index(true);
            let mut sim = Simulator::from_options(&opts).map_err(|e| e.to_string())?;
            let out = sim.run(max_time).map_err(|e| e.to_string())?;
            let db = sim.wavedb();
            let mut source_texts = BTreeMap::new();
            source_texts.insert(path.display().to_string(), text);
            Ok(LoadedWorkspace {
                title: format!("SV: {title}"),
                demo_key: None,
                source_path: Some(path.to_path_buf()),
                db,
                sim_stdout: out.stdout,
                source_texts,
                initial_focus: None,
            })
        }
        _ => Err(format!(
            "unsupported file extension '.{ext}' (expected .sv, .v, .vcd, or .fst)"
        )),
    }
}
