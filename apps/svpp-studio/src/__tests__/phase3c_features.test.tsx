// =============================================================================
// apps/svpp-studio/src/__tests__/phase3c_features.test.tsx
// Tier 1 Vitest Suite for Full Phase 3C:
//   - Sandboxed protocol & value decoders (FSM, AXI4, APB, RV32I, Q8.8, custom)
//   - Multi-signal AXI4/APB protocol transaction synthesizer
//   - Canvas2D SimCompare red mismatch spans & decoded labels (0 NaN violations)
//   - UVM Topology, Objection Timeline & RAL Inspector panel
//   - Coverage-Hole-to-Waveform one-click witness addition
//   - Copilot clickable @timestamp chips & deterministic sv++ Verify Patch receipts
// =============================================================================

import { fireEvent, render, screen } from "@testing-library/react";
import { beforeEach, describe, expect, it, vi } from "vitest";
import { buildMockVerifyPatchReceipt } from "../backend/mockAnalysis";
import { createMockWorkspace } from "../mockData";
import { CoveragePanel } from "../components/CoveragePanel";
import { ProposalsCopilot } from "../components/ProposalsCopilot";
import { UvmPanel } from "../components/UvmPanel";
import type {
  CopilotMessage,
  CoverageReportPayload,
  DiffMismatchSpan,
  SignalTraceRow,
  SnippetReceipt,
  UvmReportPayload,
  WaveSegment,
} from "../types";
import { renderWaveformCanvas, RULER_H, type DisplayRow } from "../waveform/canvasRenderer";
import {
  decodeProtocolTransactions,
  decodeSegmentWithPlugin,
  registerCustomDecoder,
} from "../waveform/decoders";
import { getGlobalCanvasAudit, resetGlobalCanvasAudit } from "../waveform/validatingCanvasProxy";

function makeSeg(t0: number, t1: number, hex: string, dec: string, bit4: "0" | "1" | null = null): WaveSegment {
  return {
    t_start: t0,
    t_end: t1,
    value: `32'h${hex}`,
    hex,
    bin: "00000000",
    dec,
    signed_dec: dec,
    bit4,
    has_x: false,
    has_z: false,
    forced: false,
  };
}

function makeMock2dContext(): {
  ctx: CanvasRenderingContext2D;
  calls: { fn: string; args: unknown[] }[];
} {
  const calls: { fn: string; args: unknown[] }[] = [];
  const base: Record<string, unknown> = {
    fillStyle: "#000",
    strokeStyle: "#000",
    lineWidth: 1,
    font: "10px monospace",
    textBaseline: "middle",
    textAlign: "left",
    globalAlpha: 1,
  };
  for (const name of [
    "setTransform",
    "fillRect",
    "strokeRect",
    "beginPath",
    "moveTo",
    "lineTo",
    "closePath",
    "stroke",
    "fill",
    "fillText",
    "save",
    "restore",
    "clip",
    "rect",
    "setLineDash",
  ]) {
    base[name] = (...args: unknown[]) => {
      calls.push({ fn: name, args });
    };
  }
  return { ctx: base as unknown as CanvasRenderingContext2D, calls };
}

describe("Phase 3C-1: Protocol Decoders & SimCompare Canvas2D Mismatch Overlays", () => {
  beforeEach(() => {
    resetGlobalCanvasAudit();
  });

  it("decodes FSM, AXI4, APB, RISC-V RV32I, Q8.8 & custom plugin values without subprocesses", () => {
    expect(decodeSegmentWithPlugin("fsm_enum", makeSeg(0, 10, "02", "2"), 3)?.text).toBe("RUN");
    expect(decodeSegmentWithPlugin("fsm_enum", makeSeg(0, 10, "07", "7"), 3)?.text).toBe("ERR");
    expect(decodeSegmentWithPlugin("axi4_resp", makeSeg(0, 10, "02", "2"), 2)?.text).toBe("SLVERR");
    expect(decodeSegmentWithPlugin("apb_phase", makeSeg(0, 10, "01", "1"), 2)?.text).toBe("SETUP");
    expect(decodeSegmentWithPlugin("riscv_rv32i", makeSeg(0, 10, "00000013", "19"), 32)?.text).toBe("nop");
    expect(decodeSegmentWithPlugin("fixed_q8", makeSeg(0, 10, "0180", "384"), 16)?.text).toBe("1.50");

    registerCustomDecoder("custom_noc", "NoC Flit", (s) => ({
      text: `FLIT_${s.hex.toUpperCase()}`,
      color: "#8b5cf6",
    }));
    expect(decodeSegmentWithPlugin("custom_noc" as never, makeSeg(0, 10, "ab", "171"), 8)?.text).toBe(
      "FLIT_AB",
    );
  });

  it("synthesizes multi-signal AXI4 and APB protocol transactions", () => {
    const mkRow = (name: string, width: number, segments: WaveSegment[]): SignalTraceRow => ({
      path: `top.${name}`,
      name,
      scope: "top",
      width,
      signed: false,
      in_cone: false,
      transitions: segments.length,
      value_at_c1: "0",
      hex_at_c1: "0",
      bin_at_c1: "0",
      dec_at_c1: "0",
      signed_dec_at_c1: "0",
      has_x_at_c1: false,
      has_z_at_c1: false,
      segments,
    });

    const axiRows = [
      mkRow("awvalid", 1, [makeSeg(0, 10, "0", "0", "0"), makeSeg(10, 30, "1", "1", "1")]),
      mkRow("awready", 1, [makeSeg(0, 30, "1", "1", "1")]),
      mkRow("awaddr", 32, [makeSeg(0, 30, "1000", "4096")]),
      mkRow("bresp", 2, [makeSeg(0, 30, "0", "0")]),
    ];
    const axiTxns = decodeProtocolTransactions(axiRows, "axi4");
    expect(axiTxns).toHaveLength(1);
    expect(axiTxns[0].label).toContain("AXI 0x1000 [OKAY]");

    const apbRows = [
      mkRow("psel", 1, [makeSeg(0, 20, "1", "1", "1")]),
      mkRow("penable", 1, [makeSeg(0, 20, "1", "1", "1")]),
      mkRow("pwrite", 1, [makeSeg(0, 20, "1", "1", "1")]),
      mkRow("paddr", 16, [makeSeg(0, 20, "0040", "64")]),
    ];
    const apbTxns = decodeProtocolTransactions(apbRows, "apb");
    expect(apbTxns).toHaveLength(1);
    expect(apbTxns[0].label).toContain("APB WR 0x0040");
  });

  it("paints SimCompare red mismatch spans & decoded FSM labels on Canvas2D with 0 NaN violations", () => {
    const row: SignalTraceRow = {
      path: "top.state",
      name: "state",
      scope: "top",
      width: 3,
      signed: false,
      in_cone: false,
      transitions: 2,
      value_at_c1: "3'h2",
      hex_at_c1: "2",
      bin_at_c1: "010",
      dec_at_c1: "2",
      signed_dec_at_c1: "2",
      has_x_at_c1: false,
      has_z_at_c1: false,
      segments: [makeSeg(0, 40, "0", "0"), makeSeg(40, 80, "2", "2")],
    };
    const displayRows: DisplayRow[] = [
      { kind: "signal", row, cfg: { decoder: "fsm_enum" }, isExpanded: false, rawIndex: 0, height: 28, y: RULER_H },
    ];
    const diffSpans: DiffMismatchSpan[] = [
      { signal: "top.state", t_start: 40, t_end: 65, ref_value: "3'h1", dut_value: "3'h2", classification: "value_mismatch" },
    ];

    const canvas = document.createElement("canvas");
    const mock = makeMock2dContext();
    vi.spyOn(canvas, "getContext").mockReturnValue(mock.ctx);

    renderWaveformCanvas({
      canvas,
      canvasW: 600,
      totalH: RULER_H + 40,
      displayRows,
      annotations: [],
      markers: [],
      diffSpans,
      showDiffOverlay: true,
      tStart: 0,
      tEnd: 80,
      c1: 40,
      c2: 65,
      radix: "hex",
      theme: "graphite-mono-light",
      timescale: {
        timeunit_exp: -9,
        timeprecision_exp: -9,
        time_precision_step: 1,
        time_unit_label: "ns",
        timescale_str: "1ns/1ns",
      },
      hover: null,
    });

    const texts = mock.calls.filter((c) => c.fn === "fillText").map((c) => String(c.args[0]));
    expect(texts).toContain("IDLE");
    expect(texts).toContain("RUN");
    expect(texts).toContain("≠");
    expect(getGlobalCanvasAudit().nanViolations).toHaveLength(0);
  });
});

describe("Phase 3C-2: UVM/RAL Inspector, Coverage-Hole-to-Wave & Copilot Verify Patch", () => {
  it("renders UVM Topology, Objection Timeline, and RAL DRIFT table with Wave jump", () => {
    const onJump = vi.fn();
    const onAdd = vi.fn();
    const report: UvmReportPayload = {
      schema: "svpp.uvm/1",
      query_time: 50,
      has_uvm_classes: true,
      components: [
        { name: "u_env", path: "uvm_test_top.u_env", role: "uvm_env", signal_count: 4, ports: ["ap_out"], connected: true },
      ],
      objections: [
        { component: "uvm_test_top", phase: "run_phase", action: "raise", time: 0, count: 1, loc: "tb.sv:10" },
        { component: "uvm_test_top", phase: "run_phase", action: "drop", time: 50, count: 0, loc: "tb.sv:45" },
      ],
      ral_registers: [
        {
          block: "ctrl_ral",
          name: "status_reg",
          signal_path: "top.status_reg",
          offset: "0x0000",
          access: "RW",
          width: 8,
          desired: "8'h00",
          mirrored: "8'h00",
          hardware: "8'hXX",
          mismatch: true,
          last_access_time: 40,
        },
      ],
    };

    render(
      <UvmPanel
        report={report}
        onRefresh={vi.fn()}
        onJumpSignalTime={onJump}
        onAddSignalsToWave={onAdd}
      />,
    );

    expect(screen.getByTestId("uvm-ral-status_reg")).toHaveTextContent("DRIFT");
    fireEvent.click(screen.getByTestId("uvm-ral-wave-status_reg"));
    expect(onAdd).toHaveBeenCalledWith(["top.status_reg"]);
    expect(onJump).toHaveBeenCalledWith("top.status_reg", 40);

    fireEvent.click(screen.getByTestId("uvm-tab-topology"));
    expect(screen.getByTestId("uvm-comp-u_env")).toHaveTextContent("uvm_env");

    fireEvent.click(screen.getByTestId("uvm-tab-objections"));
    expect(screen.getByTestId("uvm-objection-0")).toHaveTextContent("RAISE");
  });

  it("supports Coverage-Hole-to-Waveform +Wave button with hole-effect ranking", () => {
    const onAdd = vi.fn();
    const report: CoverageReportPayload = {
      overall_pct: 62.5,
      functional_pct: 50,
      code_coverage: {
        line: { covered: 10, total: 12, pct: 83.3 },
        branch: { covered: 5, total: 8, pct: 62.5 },
        toggle: { covered: 16, total: 20, pct: 80 },
        fsm: { covered: 2, total: 4, pct: 50 },
      },
      covergroups: [
        {
          name: "cg_pipe",
          pct: 50,
          samples: 20,
          coverpoints: [
            {
              name: "cp_stage1",
              pct: 50,
              bins: [
                { name: "low", hits: 10, goal: 1, pct: 100 },
                { name: "high", hits: 0, goal: 1, pct: 0 },
              ],
            },
          ],
          crosses: [{ name: "cx_stage1_out", pct: 25, covered: 1, total: 4 }],
        },
      ],
      ucis_available: true,
    };

    render(
      <CoveragePanel
        report={report}
        knownSignals={["top.stage1_q", "top.data_out"]}
        onRefresh={vi.fn()}
        onAddSignalsToWave={onAdd}
      />,
    );

    fireEvent.click(screen.getByTestId("cov-hole-add-wave-cg_pipe-cp_stage1"));
    expect(onAdd).toHaveBeenCalledWith(["top.stage1_q"]);

    fireEvent.click(screen.getByTestId("cov-cross-add-wave-cg_pipe-cx_stage1_out"));
    expect(onAdd).toHaveBeenCalledWith(["top.stage1_q", "top.data_out"]);
  });

  it("keeps timestamps clickable and never certifies a snippet or historical PASS", () => {
    const onJump = vi.fn();
    const onVerify = vi.fn();
    const messages: CopilotMessage[] = [
      {
        id: "m-patch-1",
        role: "assistant",
        headline: "Proposed Fix",
        detail:
          "Root cause occurs at [45ns]. Suggested reset fix:\n```sv\nmodule top; logic q = 0; endmodule\n```",
        citations: [],
        verifyReceipt: {
          schema: "svpp.verify_patch/1",
          path: "top.sv",
          verdict: "PASS",
          compile_ok: true,
          compile_errors: [],
          assertions_passed: 1,
          assertions_failed: 0,
          x_signals_before: 2,
          x_signals_after: 0,
          x_eliminated: true,
          end_time: 80,
          diff_count: 1,
          summary: "PASS: compiled & simulated to t=80 (X: 2->0)",
        },
      },
    ];

    const panel = (items: CopilotMessage[]) => (
      <ProposalsCopilot
        decisions={[]}
        messages={items}
        ollamaUrl="http://127.0.0.1:11434"
        aiLoading={false}
        c1={45}
        sourceFiles={["demo/x_origin_pipe.sv"]}
        onResolveDecision={vi.fn()}
        onDismissDecision={vi.fn()}
        onAskOllama={vi.fn()}
        onDiagnoseOllama={vi.fn()}
        onJumpSource={vi.fn()}
        onJumpSignalTime={onJump}
        onVerifyPatch={onVerify}
      />
    );

    const { rerender } = render(panel(messages));
    expect(screen.getByRole("button", { name: "Run snippet" })).toBeEnabled();
    fireEvent.click(screen.getByTestId("copilot-ts-chip-45"));
    expect(onJump).toHaveBeenCalledWith(null, 45);

    fireEvent.click(screen.getByTestId("copilot-verify-patch-btn"));
    expect(onVerify).toHaveBeenCalledWith(
      "demo/x_origin_pipe.sv",
      "module top; logic q = 0; endmodule",
      "m-patch-1",
    );

    const chip = () => screen.getByTestId("copilot-verify-receipt");
    expect(chip()).toHaveTextContent("Fix unverified");
    expect(chip().title).not.toContain("PASS");

    const preview = buildMockVerifyPatchReceipt(createMockWorkspace(), "other.sv", "module other; endmodule");
    expect(preview).toMatchObject({ verified: false, compile_ok: null, reason: "preview" });
    expect(preview).not.toHaveProperty("assertions_passed");
    rerender(panel([{ ...messages[0], verifyReceipt: preview }]));
    expect(chip()).toHaveTextContent("Preview only");

    const receipt: SnippetReceipt = {
      schema: "svpp.verify_patch/2", scope: "snippet", path: "top.sv", verified: false,
      verdict: "UNVERIFIED", reason: "no_checks", compile_ok: true,
      compile_errors: [], summary: "Rerun the original test.",
    };
    rerender(panel([{ ...messages[0], verifyReceipt: receipt }]));
    expect(chip()).toHaveTextContent("Fix unverified");
    rerender(panel([{ ...messages[0], verifyReceipt: {
      ...receipt, reason: "time_limit",
    } }]));
    expect(chip()).toHaveTextContent("Time limit · Fix unverified");
    rerender(panel([{ ...messages[0], verifyReceipt: {
      ...receipt, reason: "compile_error", verdict: "FAIL", compile_ok: false,
      compile_errors: ["top.sv:1: syntax error"],
    } }]));
    expect(chip()).toHaveTextContent("Snippet failed");
    expect(chip().title).toContain("syntax error");
  });
});
