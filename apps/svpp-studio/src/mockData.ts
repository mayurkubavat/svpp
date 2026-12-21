// Deterministic mock workspace, 4-state waveform database, RTL sources, and
// `svpp.evidence/1` responses used in browser preview, MCP App fallback, and Vitest.

import type {
  DemoKey,
  EvidencePacket,
  SignalTraceRow,
  UiState,
  WaveSegment,
  WaveformWindowPayload,
  WorkspaceSummary,
} from "./types";

/** Bundled SystemVerilog source texts for the interactive runnable demos. */
export const DEMO_SOURCES: Record<string, string> = {
  "demo/x_origin_pipe.sv": `module x_origin_pipe;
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
    #40 $display("done data_out=%h", data_out);
    $finish;
  end
endmodule
`,
  "demo/sync_counter.sv": `module sync_counter;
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
endmodule
`,
  "demo/tristate_bus.sv": `module tristate_bus;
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
endmodule
`,
};

function makeClockSegments(tStart: number, tEnd: number): WaveSegment[] {
  const segs: WaveSegment[] = [];
  let cur = Math.max(0, Math.floor(tStart / 5) * 5);
  while (cur < tEnd) {
    const next = Math.min(tEnd, cur + 5);
    const val = Math.floor(cur / 5) % 2 === 1 ? "1" : "0";
    if (next > tStart) {
      segs.push({
        t_start: Math.max(tStart, cur),
        t_end: next,
        value: `1'b${val}`,
        hex: val,
        bin: val,
        dec: val,
        signed_dec: val,
        bit4: val,
        has_x: false,
        has_z: false,
        forced: false,
      });
    }
    cur = next;
  }
  return segs;
}

function busSeg(
  t_start: number,
  t_end: number,
  width: number,
  val: string,
  hex: string,
  bin: string,
  dec: string | null,
  has_x = false,
  has_z = false,
): WaveSegment {
  return {
    t_start,
    t_end,
    value: val,
    hex,
    bin,
    dec,
    signed_dec: dec,
    bit4: width === 1 ? (has_x ? "X" : has_z ? "Z" : bin === "1" ? "1" : "0") : null,
    has_x,
    has_z,
    forced: false,
  };
}

/** Builds a deterministic `find_x_origin` evidence packet for the X-Origin pipeline demo. */
export function createMockXOriginEvidence(): EvidencePacket {
  return {
    schema: "svpp.evidence/1",
    kind: "find_x_origin",
    status: "ok",
    token_estimate: 412,
    max_tokens: 1800,
    truncated: false,
    payload: {
      target: "x_origin_pipe.data_out",
      query_time: 35,
      found: true,
      target_value: "8'hxx",
      origin_signal: "x_origin_pipe.stage1_q",
      origin_time: 0,
      origin_delta: 0,
      origin_value: "8'hxx",
      injection_kind: "uninit",
      origin_process: "always_ff_1",
      origin_stmt_id: 4,
      origin_loc: "demo/x_origin_pipe.sv:6",
      origin_branches: [
        {
          loc: "demo/x_origin_pipe.sv:15",
          kind: "if",
          condition: "!rst_n",
          evaluated: "1'b1",
          taken: true,
        },
      ],
      chain: [
        {
          depth: 0,
          signal: "x_origin_pipe.data_out",
          time: 35,
          delta: 1,
          value: "8'hxx",
          has_x: true,
          has_z: false,
          process: "always_ff_2",
          stmt_id: 14,
          loc: "demo/x_origin_pipe.sv:34",
          branches: [
            {
              loc: "demo/x_origin_pipe.sv:27",
              kind: "if",
              condition: "!rst_n",
              evaluated: "1'b0",
              taken: false,
            },
          ],
          x_inputs: ["x_origin_pipe.stage2_q"],
        },
        {
          depth: 1,
          signal: "x_origin_pipe.stage2_q",
          time: 25,
          delta: 1,
          value: "8'hxx",
          has_x: true,
          has_z: false,
          process: "always_ff_2",
          stmt_id: 13,
          loc: "demo/x_origin_pipe.sv:33",
          branches: [
            {
              loc: "demo/x_origin_pipe.sv:27",
              kind: "if",
              condition: "!rst_n",
              evaluated: "1'b0",
              taken: false,
            },
          ],
          x_inputs: ["x_origin_pipe.stage1_q"],
        },
        {
          depth: 2,
          signal: "x_origin_pipe.stage1_q",
          time: 0,
          delta: 0,
          value: "8'hxx",
          has_x: true,
          has_z: false,
          process: "always_ff_1",
          stmt_id: 4,
          loc: "demo/x_origin_pipe.sv:6",
          branches: [
            {
              loc: "demo/x_origin_pipe.sv:15",
              kind: "if",
              condition: "!rst_n",
              evaluated: "1'b1",
              taken: true,
            },
          ],
          x_inputs: [],
        },
      ],
    },
  };
}

/** Creates a complete preview/test {@link WorkspaceSummary} for the selected demo scenario. */
export function createMockWorkspace(demo: DemoKey = "x-origin"): WorkspaceSummary {
  if (demo === "tristate") {
    const ui: UiState = {
      schema: "svpp.ui_state/1",
      revision: 3,
      active_panel: "waveform",
      session_id: "mock-tristate",
      viewport: { t_start: 0, t_end: 120, cursor_primary: 75, cursor_secondary: 65 },
      watched_signals: [
        "tristate_bus.clk",
        "tristate_bus.drv_a",
        "tristate_bus.drv_b",
        "tristate_bus.bus",
        "tristate_bus.sampled",
      ],
      highlighted_cone: ["tristate_bus.sampled", "tristate_bus.bus"],
      selected_scope: "tristate_bus",
      annotations: [
        {
          id: 1,
          time: 62,
          signal_path: "tristate_bus.bus",
          label: "Bus contention @ demo/tristate_bus.sv:12",
          severity: "error",
        },
      ],
      decisions: [],
    };
    return {
      title: "Demo: Tri-State Bus",
      demo_key: "tristate",
      source_path: null,
      end_time: 120,
      timeunit_exp: -9,
      timeprecision_exp: -12,
      time_precision_step: 1,
      time_unit_label: "ps",
      timescale_str: "1ns / 1ps",
      signal_count: 7,
      driver_port: 7474,
      mcp_bridge: {
        enabled: true,
        dir: "~/.svpp/live-bridge",
        commands_processed: 0,
        last_command: null,
      },
      sim_control: {
        available: true,
        time: 102,
        delta_count: 34,
        stop_reason: "finished",
        finished: true,
        max_time: 120,
        backend: "cpu-scalar",
        under_ai: false,
        forced_count: 0,
      },
      mcp_decision_ids: [],
      ollama_url: "http://localhost:11434",
      ai_busy: false,
      sim_stdout: "",
      focused_source: { file: "demo/tristate_bus.sv", line: 12 },
      source_files: ["demo/tristate_bus.sv"],
      scopes: [
        {
          scope: "tristate_bus",
          signals: [
            { path: "tristate_bus.clk", name: "clk", scope: "tristate_bus", width: 1, signed: false, value_at_c1: "1'b1", has_x: false, has_z: false, watched: true, in_cone: false },
            { path: "tristate_bus.drv_a", name: "drv_a", scope: "tristate_bus", width: 1, signed: false, value_at_c1: "1'b1", has_x: false, has_z: false, watched: true, in_cone: false },
            { path: "tristate_bus.drv_b", name: "drv_b", scope: "tristate_bus", width: 1, signed: false, value_at_c1: "1'b1", has_x: false, has_z: false, watched: true, in_cone: false },
            { path: "tristate_bus.bus", name: "bus", scope: "tristate_bus", width: 4, signed: false, value_at_c1: "4'hx", has_x: true, has_z: false, watched: true, in_cone: true },
            { path: "tristate_bus.sampled", name: "sampled", scope: "tristate_bus", width: 4, signed: false, value_at_c1: "4'hx", has_x: true, has_z: false, watched: true, in_cone: true },
          ],
        },
      ],
      console: [
        { source: "system", headline: "Loaded Demo: Tri-State Bus", detail: "7 signals, end_time=120 ticks" },
      ],
      ui_state: ui,
      last_evidence: null,
    };
  }

  if (demo === "counter") {
    const ui: UiState = {
      schema: "svpp.ui_state/1",
      revision: 2,
      active_panel: "waveform",
      session_id: "mock-counter",
      viewport: { t_start: 0, t_end: 160, cursor_primary: 55, cursor_secondary: 45 },
      watched_signals: [
        "sync_counter.clk",
        "sync_counter.rst_n",
        "sync_counter.en",
        "sync_counter.count",
        "sync_counter.wrap",
      ],
      highlighted_cone: ["sync_counter.count", "sync_counter.en"],
      selected_scope: "sync_counter",
      annotations: [],
      decisions: [],
    };
    return {
      title: "Demo: 4-bit Sync Counter",
      demo_key: "counter",
      source_path: null,
      end_time: 160,
      timeunit_exp: -9,
      timeprecision_exp: -9,
      time_precision_step: 1,
      time_unit_label: "ns",
      timescale_str: "1ns / 1ns",
      signal_count: 5,
      driver_port: 7474,
      mcp_bridge: {
        enabled: true,
        dir: "~/.svpp/live-bridge",
        commands_processed: 0,
        last_command: null,
      },
      sim_control: {
        available: true,
        time: 160,
        delta_count: 58,
        stop_reason: "time_limit",
        finished: false,
        max_time: 160,
        backend: "cpu-scalar",
        under_ai: false,
        forced_count: 0,
      },
      mcp_decision_ids: [],
      ollama_url: "http://localhost:11434",
      ai_busy: false,
      sim_stdout: "",
      focused_source: { file: "demo/sync_counter.sv", line: 15 },
      source_files: ["demo/sync_counter.sv"],
      scopes: [
        {
          scope: "sync_counter",
          signals: [
            { path: "sync_counter.clk", name: "clk", scope: "sync_counter", width: 1, signed: false, value_at_c1: "1'b1", has_x: false, has_z: false, watched: true, in_cone: false },
            { path: "sync_counter.rst_n", name: "rst_n", scope: "sync_counter", width: 1, signed: false, value_at_c1: "1'b1", has_x: false, has_z: false, watched: true, in_cone: false },
            { path: "sync_counter.en", name: "en", scope: "sync_counter", width: 1, signed: false, value_at_c1: "1'b1", has_x: false, has_z: false, watched: true, in_cone: true },
            { path: "sync_counter.count", name: "count", scope: "sync_counter", width: 4, signed: false, value_at_c1: "4'h4", has_x: false, has_z: false, watched: true, in_cone: true },
            { path: "sync_counter.wrap", name: "wrap", scope: "sync_counter", width: 1, signed: false, value_at_c1: "1'b0", has_x: false, has_z: false, watched: true, in_cone: false },
          ],
        },
      ],
      console: [
        { source: "system", headline: "Loaded Demo: 4-bit Sync Counter", detail: "5 signals, end_time=160 ticks" },
      ],
      ui_state: ui,
      last_evidence: null,
    };
  }

  const xEvidence = createMockXOriginEvidence();
  const ui: UiState = {
    schema: "svpp.ui_state/1",
    revision: 5,
    active_panel: "waveform",
    session_id: "studio-live",
    viewport: { t_start: 0, t_end: 140, cursor_primary: 35, cursor_secondary: 25 },
    watched_signals: [
      "x_origin_pipe.clk",
      "x_origin_pipe.rst_n",
      "x_origin_pipe.valid_in",
      "x_origin_pipe.data_in",
      "x_origin_pipe.stage1_q",
      "x_origin_pipe.stage2_q",
      "x_origin_pipe.data_out",
    ],
    highlighted_cone: [
      "x_origin_pipe.data_out",
      "x_origin_pipe.stage2_q",
      "x_origin_pipe.stage1_q",
    ],
    selected_scope: "x_origin_pipe",
    annotations: [
      {
        id: 1,
        time: 0,
        signal_path: "x_origin_pipe.stage1_q",
        label: "X origin @ demo/x_origin_pipe.sv:6",
        severity: "error",
      },
    ],
    decisions: [
      {
        id: 1,
        title: "X-propagation detected on x_origin_pipe.data_out",
        summary:
          "Deterministic `find_x_origin` traced `x_origin_pipe.data_out` at t=35 back to `x_origin_pipe.stage1_q` (demo/x_origin_pipe.sv:6).",
        options: [
          {
            id: "focus_origin",
            label: "Zoom to X Origin",
            description: "Center viewport around t=0 and highlight causal cone",
          },
          {
            id: "inspect_all",
            label: "Inspect Full Scope",
            description: "Run inspect_state across all signals at cursor C1",
          },
          {
            id: "ask_ollama",
            label: "Diagnose with Ollama",
            description: "Send bounded svpp.evidence/1 packet to local Ollama for fix suggestion",
          },
        ],
        status: { state: "pending" },
      },
    ],
  };

  return {
    title: "Demo: X-Origin Pipeline Bug",
    demo_key: "x-origin",
    source_path: null,
    end_time: 140,
    timeunit_exp: -9,
    timeprecision_exp: -9,
    time_precision_step: 1,
    time_unit_label: "ns",
    timescale_str: "1ns / 1ns",
    signal_count: 9,
    driver_port: 7474,
    mcp_bridge: {
      enabled: true,
      dir: "~/.svpp/live-bridge",
      commands_processed: 0,
      last_command: null,
    },
    sim_control: {
      available: true,
      time: 132,
      delta_count: 42,
      stop_reason: "finished",
      finished: true,
      max_time: 140,
      backend: "cpu-scalar",
      under_ai: false,
      forced_count: 0,
    },
    mcp_decision_ids: [],
    ollama_url: "http://localhost:11434",
    ai_busy: false,
    sim_stdout: "done data_out=a6\n",
    focused_source: { file: "demo/x_origin_pipe.sv", line: 6 },
    source_files: ["demo/x_origin_pipe.sv"],
    scopes: [
      {
        scope: "x_origin_pipe",
        signals: [
          { path: "x_origin_pipe.clk", name: "clk", scope: "x_origin_pipe", width: 1, signed: false, value_at_c1: "1'b1", has_x: false, has_z: false, watched: true, in_cone: false },
          { path: "x_origin_pipe.rst_n", name: "rst_n", scope: "x_origin_pipe", width: 1, signed: false, value_at_c1: "1'b1", has_x: false, has_z: false, watched: true, in_cone: false },
          { path: "x_origin_pipe.valid_in", name: "valid_in", scope: "x_origin_pipe", width: 1, signed: false, value_at_c1: "1'b1", has_x: false, has_z: false, watched: true, in_cone: false },
          { path: "x_origin_pipe.data_in", name: "data_in", scope: "x_origin_pipe", width: 8, signed: false, value_at_c1: "8'h12", has_x: false, has_z: false, watched: true, in_cone: false },
          { path: "x_origin_pipe.stage1_q", name: "stage1_q", scope: "x_origin_pipe", width: 8, signed: false, value_at_c1: "8'h48", has_x: false, has_z: false, watched: true, in_cone: true },
          { path: "x_origin_pipe.stage2_q", name: "stage2_q", scope: "x_origin_pipe", width: 8, signed: false, value_at_c1: "8'hxx", has_x: true, has_z: false, watched: true, in_cone: true },
          { path: "x_origin_pipe.data_out", name: "data_out", scope: "x_origin_pipe", width: 8, signed: false, value_at_c1: "8'hxx", has_x: true, has_z: false, watched: true, in_cone: true },
        ],
      },
    ],
    console: [
      { source: "system", headline: "Loaded Demo: X-Origin Pipeline Bug", detail: "9 signals, end_time=140 ticks" },
      { source: "driver", headline: "Live AI UI driver listening on http://127.0.0.1:7474", detail: "Endpoints: GET /health, GET /ui/state, POST /ui/command" },
      { source: "evidence", headline: "find_x_origin (status=ok, ~412 tok)", detail: "" },
    ],
    ui_state: ui,
    last_evidence: xEvidence,
  };
}

/** Synthesizes a 4-state {@link WaveformWindowPayload} aligned with the workspace viewport. */
export function createMockWaveformWindow(ws: WorkspaceSummary): WaveformWindowPayload {
  const vp = ws.ui_state.viewport;
  const coneSet = new Set(ws.ui_state.highlighted_cone);
  const tStart = vp.t_start;
  const tEnd = Math.max(tStart + 1, vp.t_end);

  const buildRow = (path: string): SignalTraceRow => {
    const parts = path.split(".");
    const name = parts[parts.length - 1] ?? path;
    const scope = parts.slice(0, -1).join(".");
    const inCone = coneSet.has(path);

    if (name === "clk") {
      const segs = makeClockSegments(tStart, tEnd);
      return {
        path, scope, name, width: 1, signed: false, in_cone: inCone,
        value_at_c1: "1'b1", hex_at_c1: "1", bin_at_c1: "1", dec_at_c1: "1", signed_dec_at_c1: "1",
        has_x_at_c1: false, has_z_at_c1: false, transitions: Math.max(0, segs.length - 1), segments: segs,
      };
    }

    if (name === "bus") {
      const segs = [
        busSeg(0, 12, 4, "4'bzzzz", "z", "zzzz", null, false, true),
        busSeg(12, 32, 4, "4'h5", "5", "0101", "5", false, false),
        busSeg(32, 42, 4, "4'bzzzz", "z", "zzzz", null, false, true),
        busSeg(42, 62, 4, "4'ha", "a", "1010", "10", false, false),
        busSeg(62, 82, 4, "4'hx", "x", "xxxx", null, true, false),
        busSeg(82, 120, 4, "4'h5", "5", "0101", "5", false, false),
      ];
      return {
        path, scope, name, width: 4, signed: false, in_cone: inCone,
        value_at_c1: "4'hx", hex_at_c1: "x", bin_at_c1: "xxxx", dec_at_c1: null, signed_dec_at_c1: null,
        has_x_at_c1: true, has_z_at_c1: false, transitions: segs.length - 1, segments: segs,
      };
    }

    if (name === "stage1_q") {
      const segs = [
        busSeg(0, 35, 8, "8'hxx", "xx", "xxxxxxxx", null, true, false),
        busSeg(35, 45, 8, "8'h48", "48", "01001000", "72", false, false),
        busSeg(45, 75, 8, "8'h6e", "6e", "01101110", "110", false, false),
        busSeg(75, 140, 8, "8'hff", "ff", "11111111", "255", false, false),
      ];
      return {
        path, scope, name, width: 8, signed: false, in_cone: inCone,
        value_at_c1: "8'h48", hex_at_c1: "48", bin_at_c1: "01001000", dec_at_c1: "72", signed_dec_at_c1: "72",
        has_x_at_c1: false, has_z_at_c1: false, transitions: 3, segments: segs,
      };
    }

    if (name === "stage2_q" || name === "data_out") {
      const segs = [
        busSeg(0, 15, 8, "8'h00", "00", "00000000", "0", false, false),
        busSeg(15, 45, 8, "8'hxx", "xx", "xxxxxxxx", null, true, false),
        busSeg(45, 75, 8, "8'h49", "49", "01001001", "73", false, false),
        busSeg(75, 140, 8, "8'h6f", "6f", "01101111", "111", false, false),
      ];
      return {
        path, scope, name, width: 8, signed: false, in_cone: inCone,
        value_at_c1: "8'hxx", hex_at_c1: "xx", bin_at_c1: "xxxxxxxx", dec_at_c1: null, signed_dec_at_c1: null,
        has_x_at_c1: true, has_z_at_c1: false, transitions: 3, segments: segs,
      };
    }

    if (name === "rst_n" || name === "valid_in" || name === "en" || name === "drv_a" || name === "drv_b" || name === "wrap") {
      const segs = [
        busSeg(0, 12, 1, "1'b0", "0", "0", "0"),
        busSeg(12, Math.max(40, tEnd), 1, "1'b1", "1", "1", "1"),
      ];
      return {
        path, scope, name, width: 1, signed: false, in_cone: inCone,
        value_at_c1: "1'b1", hex_at_c1: "1", bin_at_c1: "1", dec_at_c1: "1", signed_dec_at_c1: "1",
        has_x_at_c1: false, has_z_at_c1: false, transitions: 1, segments: segs,
      };
    }

    const segs = [
      busSeg(0, 32, 8, "8'h00", "00", "00000000", "0"),
      busSeg(32, 52, 8, "8'h12", "12", "00010010", "18"),
      busSeg(52, Math.max(80, tEnd), 8, "8'h34", "34", "00110100", "52"),
    ];
    return {
      path, scope, name, width: 8, signed: false, in_cone: inCone,
      value_at_c1: "8'h12", hex_at_c1: "12", bin_at_c1: "00010010", dec_at_c1: "18", signed_dec_at_c1: "18",
      has_x_at_c1: false, has_z_at_c1: false, transitions: 2, segments: segs,
    };
  };

  const rows = ws.ui_state.watched_signals.map(buildRow);
  const c1 = vp.cursor_primary ?? ws.end_time;
  const deltaCycles = rows.flatMap((row, idx) => {
    const hit = row.segments.find((seg) => seg.t_start === c1);
    if (!hit) return [];
    return [
      {
        path: row.path,
        width: row.width,
        time: c1,
        delta: idx % 3,
        value: hit.value,
        hex: hit.hex,
        has_x: hit.has_x,
        has_z: hit.has_z,
        forced: hit.forced,
        source_loc: ws.focused_source ? `${ws.focused_source.file}:${ws.focused_source.line}` : null,
      },
    ];
  });

  return {
    t_start: tStart,
    t_end: tEnd,
    end_time: ws.end_time,
    timeunit_exp: ws.timeunit_exp ?? -9,
    timeprecision_exp: ws.timeprecision_exp ?? -9,
    time_precision_step: ws.time_precision_step ?? 1,
    time_unit_label: ws.time_unit_label ?? "ns",
    timescale_str: ws.timescale_str ?? "1ns / 1ns",
    cursor_primary: vp.cursor_primary,
    cursor_secondary: vp.cursor_secondary,
    rows,
    delta_cycles: deltaCycles,
  };
}
