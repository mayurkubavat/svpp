import { fireEvent, render, screen, waitFor, within } from "@testing-library/react";
import { beforeEach, describe, expect, it, vi } from "vitest";
import { App } from "../App";
import { resetMockBackend } from "../backend";
import { AssertionsPanel } from "../components/AssertionsPanel";
import { BreakpointsPanel } from "../components/BreakpointsPanel";
import { ConeSchematic } from "../components/ConeSchematic";
import { CoveragePanel } from "../components/CoveragePanel";
import { DesignTree } from "../components/DesignTree";
import { DiagnosticsPanel } from "../components/DiagnosticsPanel";
import { EvidenceConsole } from "../components/EvidenceConsole";
import { PowerPanel } from "../components/PowerPanel";
import { ProposalsCopilot } from "../components/ProposalsCopilot";
import { SourceView } from "../components/SourceView";
import { TraceView } from "../components/TraceView";
import { UvmPanel } from "../components/UvmPanel";
import { TraceContextMenu } from "../waveform/TraceContextMenu";
import type {
  AssertionsReportPayload,
  BreakpointEntry,
  CoverageReportPayload,
  DiagnosticsReportPayload,
  EvidencePacket,
  PowerReportPayload,
  ScopeNode,
  SignalSummary,
  SignalTraceRow,
  TraceGroup,
  UvmReportPayload,
  WaveformWindowPayload,
} from "../types";

const seg = (t_start: number, t_end: number, value: string, bit4: "0" | "1" | "X" | "Z" | null = null) => ({
  t_start,
  t_end,
  value,
  hex: value,
  bin: value,
  dec: "0",
  signed_dec: "0",
  bit4,
  has_x: false,
  has_z: false,
  forced: false,
});

const SAMPLE_ROWS: SignalTraceRow[] = [
  {
    path: "top.clk",
    scope: "top",
    name: "clk",
    width: 1,
    signed: false,
    in_cone: false,
    value_at_c1: "1'b0",
    hex_at_c1: "1'b0",
    bin_at_c1: "1'b0",
    dec_at_c1: "0",
    signed_dec_at_c1: "0",
    has_x_at_c1: false,
    has_z_at_c1: false,
    transitions: 2,
    segments: [seg(0, 10, "1'b0", "0"), seg(10, 20, "1'b1", "1"), seg(20, 100, "1'b0", "0")],
  },
  {
    path: "top.data",
    scope: "top",
    name: "data",
    width: 8,
    signed: false,
    in_cone: false,
    value_at_c1: "8'ha5",
    hex_at_c1: "8'ha5",
    bin_at_c1: "8'b10100101",
    dec_at_c1: "165",
    signed_dec_at_c1: "-91",
    has_x_at_c1: false,
    has_z_at_c1: false,
    transitions: 2,
    segments: [seg(0, 10, "8'h00"), seg(10, 20, "8'h5a"), seg(20, 100, "8'ha5")],
  },
  {
    path: "top.valid",
    scope: "top",
    name: "valid",
    width: 1,
    signed: false,
    in_cone: false,
    value_at_c1: "1'b1",
    hex_at_c1: "1'b1",
    bin_at_c1: "1'b1",
    dec_at_c1: "1",
    signed_dec_at_c1: "1",
    has_x_at_c1: false,
    has_z_at_c1: false,
    transitions: 1,
    segments: [seg(0, 10, "1'b0", "0"), seg(10, 100, "1'b1", "1")],
  },
];

const SAMPLE_WAVEFORM: WaveformWindowPayload = {
  t_start: 0,
  t_end: 100,
  end_time: 100,
  cursor_primary: 20,
  cursor_secondary: null,
  rows: SAMPLE_ROWS,
};

describe("SV++ Keyboard-Only Navigation & Help/Demos Menu Consolidation", () => {
  beforeEach(() => {
    resetMockBackend("x-origin");
  });

  it("moves Demos inside Help menu and removes top-level Demos menu", async () => {
    render(<App />);
    await waitFor(() => expect(screen.getByTestId("menu-trigger-Help")).toBeInTheDocument());

    expect(screen.queryByTestId("menu-trigger-Demos")).not.toBeInTheDocument();
    expect(screen.getByTestId("menu-trigger-File")).toBeInTheDocument();
    expect(screen.getByTestId("menu-trigger-View")).toBeInTheDocument();
    expect(screen.getByTestId("menu-trigger-Evidence")).toBeInTheDocument();

    fireEvent.click(screen.getByTestId("menu-trigger-Help"));
    const helpMenu = screen.getByTestId("menu-dropdown-Help");
    expect(within(helpMenu).getByText("Demo: X-Origin Pipeline Bug")).toBeInTheDocument();
    expect(within(helpMenu).getByText("Demo: 8-bit Sync Counter")).toBeInTheDocument();
    expect(within(helpMenu).getByText("Demo: Tri-State Bus Contention")).toBeInTheDocument();
  });

  it("supports Cmd/Ctrl+1..5 global pane focus shortcuts", async () => {
    render(<App />);
    await waitFor(() => expect(screen.getByTestId("design-hierarchy-tree")).toBeInTheDocument());

    fireEvent.keyDown(window, { key: "1", metaKey: true });
    expect(document.activeElement).toBe(screen.getByTestId("design-hierarchy-tree"));

    fireEvent.keyDown(window, { key: "3", ctrlKey: true });
    expect(document.activeElement).toBe(screen.getByTestId("source-view"));

    fireEvent.keyDown(window, { key: "4", metaKey: true });
    expect(document.activeElement).toBe(screen.getByTestId("cone-schematic"));
  });

  it("supports full svWave keyboard navigation (arrows, Enter bus/group, Alt+reorder, pan/step, G, Cmd+F, Shift+F10)", () => {
    const onSelectSignal = vi.fn();
    const onFocusTime = vi.fn();
    const onToggleExpandBus = vi.fn();
    const onReorderSignal = vi.fn();
    const onToggleGroup = vi.fn();
    const onCreateGroup = vi.fn(() => "g-new");

    const groups: TraceGroup[] = [{ id: "g1", name: "BusGrp", collapsed: false }];

    render(
      <TraceView
        waveform={SAMPLE_WAVEFORM}
        annotations={[]}
        radix="hex"
        theme="graphite-mono-light"
        selectedSignal="top.data"
        traceGroups={groups}
        traceSignalConfigs={{ "top.data": { groupId: "g1" } }}
        onFocusTime={onFocusTime}
        onZoomBy={vi.fn()}
        onSelectSignal={onSelectSignal}
        onRemoveSignal={vi.fn()}
        onRunCone={vi.fn()}
        onRunXOrigin={vi.fn()}
        onToggleExpandBus={onToggleExpandBus}
        onReorderSignal={onReorderSignal}
        onToggleGroup={onToggleGroup}
        onCreateGroup={onCreateGroup}
        onSetSignalConfig={vi.fn()}
      />,
    );

    const waveRoot = screen.getByTestId("trace-view");
    waveRoot.focus();

    // Visual order: [g1] -> top.data -> top.clk -> top.valid
    // ArrowDown from top.data -> top.clk (next visible row)
    fireEvent.keyDown(window, { key: "ArrowDown" });
    expect(onSelectSignal).toHaveBeenCalledWith("top.clk");

    // ArrowUp from top.data -> focuses group g1
    fireEvent.keyDown(window, { key: "ArrowUp" });
    expect(screen.getByTestId("trace-group-g1")).toHaveAttribute("data-kbd-focused", "true");

    // Enter on focused group -> collapses group
    fireEvent.keyDown(window, { key: "Enter" });
    expect(onToggleGroup).toHaveBeenCalledWith("g1");

    // ArrowDown returns to signal top.data; Enter expands multi-bit bus
    fireEvent.keyDown(window, { key: "ArrowDown" });
    fireEvent.keyDown(window, { key: "Enter" });
    expect(onToggleExpandBus).toHaveBeenCalledWith("top.data");

    // Shift+ArrowRight steps C1 by +1 tick
    fireEvent.keyDown(window, { key: "ArrowRight", shiftKey: true });
    expect(onFocusTime).toHaveBeenCalledWith(0, 100, 21, null);

    // ArrowRight pans viewport forward
    onFocusTime.mockClear();
    fireEvent.keyDown(window, { key: "ArrowRight" });
    expect(onFocusTime).toHaveBeenCalled();
    const [ns, ne] = onFocusTime.mock.calls[0];
    expect(ns).toBeGreaterThan(0);
    expect(ne).toBeGreaterThan(ns);

    // Alt+ArrowDown reorders selected signal
    fireEvent.keyDown(window, { key: "ArrowDown", altKey: true });
    expect(onReorderSignal).toHaveBeenCalledWith("top.data", 1);

    // Shift+F10 opens TraceContextMenu
    fireEvent.keyDown(window, { key: "F10", shiftKey: true });
    expect(screen.getByTestId("trace-context-menu")).toBeInTheDocument();
    fireEvent.keyDown(document, { key: "Escape" });
    expect(screen.queryByTestId("trace-context-menu")).not.toBeInTheDocument();

    // Cmd+F focuses wave search input
    fireEvent.keyDown(window, { key: "f", metaKey: true });
    expect(document.activeElement).toBe(screen.getByTestId("wave-search-input"));

    // Blur search input, press G -> opens inline group input
    waveRoot.focus();
    fireEvent.keyDown(window, { key: "g" });
    expect(screen.getByLabelText("New signal group name")).toBeInTheDocument();
  });

  it("supports keyboard navigation and quick radix keys inside TraceContextMenu", () => {
    const onClose = vi.fn();
    const onSetSignalConfig = vi.fn();

    render(
      <TraceContextMenu
        x={120}
        y={120}
        row={SAMPLE_ROWS[1]}
        cfg={{}}
        globalRadix="hex"
        isExpanded={false}
        traceGroups={[]}
        onClose={onClose}
        onSetSignalConfig={onSetSignalConfig}
        onRunCone={vi.fn()}
        onRunXOrigin={vi.fn()}
        onRemoveSignal={vi.fn()}
      />,
    );

    const menu = screen.getByTestId("trace-context-menu");
    const buttons = Array.from(menu.querySelectorAll<HTMLButtonElement>("button:not(:disabled)"));
    expect(buttons.length).toBeGreaterThan(3);

    // ArrowDown moves focus cleanly
    buttons[0].focus();
    fireEvent.keyDown(document, { key: "ArrowDown" });
    expect(document.activeElement).toBe(buttons[1]);

    // End jumps to last item, Home jumps back to first
    fireEvent.keyDown(document, { key: "End" });
    expect(document.activeElement).toBe(buttons[buttons.length - 1]);
    fireEvent.keyDown(document, { key: "Home" });
    expect(document.activeElement).toBe(buttons[0]);

    // Single-letter 'b' applies Binary radix and closes menu
    fireEvent.keyDown(document, { key: "b" });
    expect(onSetSignalConfig).toHaveBeenCalledWith("top.data", { radix: "bin" });
    expect(onClose).toHaveBeenCalled();
  });

  it("supports svAgent keyboard nav for / slash commands, @ mentions, prompt history, Shift+Tab, and Esc", () => {
    const onAsk = vi.fn();
    const onDiagnose = vi.fn();
    const onCancel = vi.fn();
    const onModeChange = vi.fn();

    const { rerender } = render(
      <ProposalsCopilot
        decisions={[]}
        messages={[]}
        ollamaUrl="http://127.0.0.1:11434"
        ollamaStatus={null}
        aiLoading={false}
        c1={40}
        selectedSignal="top.data"
        knownSignals={["top.clk", "top.data"]}
        sourceFiles={["rtl/top.sv"]}
        settings={{ mode: "agent", selected_model: "", keep_alive: "60m", custom_instructions: "" }}
        onResolveDecision={vi.fn()}
        onDismissDecision={vi.fn()}
        onAskOllama={onAsk}
        onDiagnoseOllama={onDiagnose}
        onCancelOllama={onCancel}
        onModeChange={onModeChange}
        onJumpSource={vi.fn()}
      />,
    );

    const input = screen.getByLabelText("Ask Ollama") as HTMLTextAreaElement;

    // 1. Slash command arrow navigation + Enter executes highlighted command (/cone)
    fireEvent.change(input, { target: { value: "/" } });
    const slashMenu = screen.getByTestId("slash-popover");
    const slashOpts = within(slashMenu).getAllByRole("option");
    expect(slashOpts[0]).toHaveAttribute("data-active", "true");
    fireEvent.keyDown(input, { key: "ArrowDown" });
    expect(slashOpts[1]).toHaveAttribute("data-active", "true");
    fireEvent.keyDown(input, { key: "Enter" });
    expect(onAsk).toHaveBeenCalledWith("Trace the active driver cone for top.data at C1.", []);

    // 2. Escape dismisses slash popover without clearing typed text
    fireEvent.change(input, { target: { value: "/" } });
    expect(screen.getByTestId("slash-popover")).toBeInTheDocument();
    fireEvent.keyDown(input, { key: "Escape" });
    expect(screen.queryByTestId("slash-popover")).not.toBeInTheDocument();
    expect(input.value).toBe("/");

    // 3. @ mention arrow navigation + Enter inserts highlighted mention chip (@C2)
    fireEvent.change(input, { target: { value: "check @" } });
    const mentionMenu = screen.getByTestId("mention-popover");
    const mentionOpts = within(mentionMenu).getAllByRole("option");
    expect(mentionOpts[0]).toHaveAttribute("data-active", "true");
    fireEvent.keyDown(input, { key: "ArrowDown" });
    expect(mentionOpts[1]).toHaveAttribute("data-active", "true");
    fireEvent.keyDown(input, { key: "Enter" });
    expect(screen.getByTestId("composer-mention-chips")).toHaveTextContent("@C2");

    // 4. Prompt history recall via ArrowUp / ArrowDown
    fireEvent.change(input, { target: { value: "first question" } });
    fireEvent.keyDown(input, { key: "Enter" });
    fireEvent.change(input, { target: { value: "second question" } });
    fireEvent.keyDown(input, { key: "Enter" });
    expect(input.value).toBe("");

    fireEvent.keyDown(input, { key: "ArrowUp" });
    expect(input.value).toBe("second question");
    fireEvent.keyDown(input, { key: "ArrowUp" });
    expect(input.value).toBe("first question");
    fireEvent.keyDown(input, { key: "ArrowDown" });
    expect(input.value).toBe("second question");
    fireEvent.keyDown(input, { key: "ArrowDown" });
    expect(input.value).toBe("");

    // 5. Shift+Tab toggles Agent <-> Ask mode
    fireEvent.keyDown(input, { key: "Tab", shiftKey: true });
    expect(onModeChange).toHaveBeenCalledWith("ask");

    // 6. Escape cancels active generation
    rerender(
      <ProposalsCopilot
        decisions={[]}
        messages={[]}
        ollamaUrl="http://127.0.0.1:11434"
        ollamaStatus={null}
        aiLoading={true}
        c1={40}
        onResolveDecision={vi.fn()}
        onDismissDecision={vi.fn()}
        onAskOllama={onAsk}
        onDiagnoseOllama={onDiagnose}
        onCancelOllama={onCancel}
        onModeChange={onModeChange}
        onJumpSource={vi.fn()}
      />,
    );
    fireEvent.keyDown(screen.getByTestId("proposals-copilot"), { key: "Escape" });
    expect(onCancel).toHaveBeenCalled();
  });

  it("supports svSource F9 breakpoint, Cmd+G Go-to-Line, and Alt+Arrow file switching", () => {
    const onSelectFile = vi.fn();
    const onJumpBranch = vi.fn();
    const onToggleLineBreakpoint = vi.fn();

    render(
      <SourceView
        file="rtl/a.sv"
        text={"module a;\n  logic x;\n  assign x = 1'b1;\nendmodule\n"}
        focusLine={3}
        sourceFiles={["rtl/a.sv", "rtl/b.sv"]}
        causalSignals={[]}
        liveSignals={[]}
        c1={10}
        onSelectFile={onSelectFile}
        onJumpBranch={onJumpBranch}
        onToggleLineBreakpoint={onToggleLineBreakpoint}
      />,
    );

    const sv = screen.getByTestId("source-view");

    // F9 toggles breakpoint on focused line 3
    fireEvent.keyDown(sv, { key: "F9" });
    expect(onToggleLineBreakpoint).toHaveBeenCalledWith("rtl/a.sv", 3);

    // Cmd+G opens Go-to-Line and jumps to line 2
    fireEvent.keyDown(sv, { key: "g", metaKey: true });
    const gotoInput = screen.getByTestId("source-goto-input");
    fireEvent.change(gotoInput, { target: { value: "2" } });
    fireEvent.submit(screen.getByTestId("source-goto-form"));
    expect(onJumpBranch).toHaveBeenCalledWith("rtl/a.sv", 2);

    // Alt+ArrowRight switches to rtl/b.sv
    fireEvent.keyDown(sv, { key: "ArrowRight", altKey: true });
    expect(onSelectFile).toHaveBeenCalledWith("rtl/b.sv");
  });

  it("supports svTree / filter focus + Escape clear and svCone DAG keyboard walk", () => {
    const scopes: ScopeNode[] = [
      {
        scope: "top",
        signals: [
          { path: "top.clk", scope: "top", name: "clk", width: 1, signed: false, value_at_c1: "1'b1", has_x: false, has_z: false, watched: true, in_cone: false },
          { path: "top.data", scope: "top", name: "data", width: 8, signed: false, value_at_c1: "8'h5a", has_x: false, has_z: false, watched: false, in_cone: false },
        ],
      },
    ];

    render(
      <DesignTree
        scopes={scopes}
        selectedSignal="top.clk"
        c1={10}
        onSelectSignal={vi.fn()}
        onToggleWatch={vi.fn()}
        onRunCone={vi.fn()}
        onRunXOrigin={vi.fn()}
      />,
    );

    const treeRoot = screen.getByTestId("design-tree");
    const filterInput = screen.getByTestId("explorer-signal-filter") as HTMLInputElement;
    fireEvent.keyDown(treeRoot, { key: "/" });
    expect(document.activeElement).toBe(filterInput);
    fireEvent.change(filterInput, { target: { value: "data" } });
    expect(filterInput.value).toBe("data");
    fireEvent.keyDown(filterInput, { key: "Escape" });
    expect(filterInput.value).toBe("");

    // svCone keyboard navigation
    const onFocusNode = vi.fn();
    const coneEvidence: EvidencePacket = {
      schema: "svpp.evidence/1",
      kind: "find_x_origin",
      truncated: false,
      summary: "X origin test",
      payload: {
        signal: "top.data_out",
        time: 40,
        origin_signal: "top.stage1",
        origin_time: 10,
        chain: [
          { signal: "top.stage1", time: 10, delta: 0, value: "8'hxx", loc: "rtl/pipe.sv:10", process: "always_ff" },
          { signal: "top.data_out", time: 40, delta: 0, value: "8'hxx", loc: "rtl/pipe.sv:22", process: "assign" },
        ],
      },
    };
    render(<ConeSchematic evidence={coneEvidence} onFocusNode={onFocusNode} />);
    const cone = screen.getByTestId("cone-schematic");
    fireEvent.keyDown(cone, { key: "ArrowRight" });
    fireEvent.keyDown(cone, { key: "Enter" });
    expect(onFocusNode).toHaveBeenCalled();
  });

  it("supports keyboard row walking & Enter activation across all 7 inspector panels", () => {
    // 1. DiagnosticsPanel
    const onDiagJump = vi.fn();
    const diagReport: DiagnosticsReportPayload = {
      error_count: 1,
      warning_count: 1,
      items: [
        { id: "d1", code: "E1001", severity: "error", message: "err 1", file: "a.sv", line: 10, col: 1, snippet: "assign a = b;" },
        { id: "d2", code: "W2001", severity: "warning", message: "warn 2", file: "b.sv", line: 25, col: 3, snippet: "logic c;" },
      ],
    };
    render(<DiagnosticsPanel report={diagReport} onRefresh={vi.fn()} onJumpSource={onDiagJump} />);
    const diagPanel = screen.getByTestId("diagnostics-panel");
    fireEvent.keyDown(diagPanel, { key: "ArrowDown" });
    fireEvent.keyDown(diagPanel, { key: "Enter" });
    expect(onDiagJump).toHaveBeenCalledWith("b.sv", 25);

    // 2. AssertionsPanel
    const onAssertJump = vi.fn();
    const assertReport: AssertionsReportPayload = {
      passed: 1,
      failed: 1,
      vacuous: 0,
      covered: 0,
      items: [
        { id: "a1", label: "p_ok", kind: "assert", status: "PASS", pass_count: 5, fail_count: 0, vacuous_count: 0, cover_count: 0, first_fail_time: null, first_hit_time: 10, loc: "a.sv:5", message: "ok" },
        { id: "a2", label: "p_bad", kind: "assert", status: "FAIL", pass_count: 0, fail_count: 2, vacuous_count: 0, cover_count: 0, first_fail_time: 42, first_hit_time: 42, loc: "a.sv:9", message: "bad" },
      ],
    };
    render(<AssertionsPanel report={assertReport} onRefresh={vi.fn()} onJumpTime={onAssertJump} />);
    const assertPanel = screen.getByTestId("assertions-panel");
    fireEvent.keyDown(assertPanel, { key: "ArrowDown" });
    fireEvent.keyDown(assertPanel, { key: "Enter" });
    expect(onAssertJump).toHaveBeenCalledWith(42, "p_bad");

    // 3. PowerPanel
    const onPowerJump = vi.fn();
    const powerReport: PowerReportPayload = {
      upf_version: "UPF 3.1",
      active_pst_state: "SLEEP",
      domains: [],
      transitions: [],
      lint_findings: [
        { id: "p1", severity: "error", code: "UPF-ISO-01", domain: "PD_DSP", message: "missing iso", loc: "pwr.upf:14" },
      ],
    };
    render(<PowerPanel report={powerReport} onRefresh={vi.fn()} onJumpSource={onPowerJump} />);
    fireEvent.keyDown(screen.getByTestId("power-panel"), { key: "Enter" });
    expect(onPowerJump).toHaveBeenCalledWith("pwr.upf", 14);

    // 4. CoveragePanel
    const onCovWave = vi.fn();
    const covReport: CoverageReportPayload = {
      overall_pct: 50,
      functional_pct: 50,
      ucis_available: true,
      code_coverage: {
        line: { covered: 5, total: 10, pct: 50 },
        branch: { covered: 5, total: 10, pct: 50 },
        toggle: { covered: 5, total: 10, pct: 50 },
        fsm: { covered: 5, total: 10, pct: 50 },
      },
      covergroups: [
        {
          name: "cg_bus",
          samples: 4,
          pct: 50,
          coverpoints: [{ name: "cp_data", pct: 50, bins: [{ name: "low", hits: 0, goal: 1, pct: 0, illegal: false }] }],
          crosses: [],
        },
      ],
    };
    render(
      <CoveragePanel
        report={covReport}
        knownSignals={["top.data"]}
        onRefresh={vi.fn()}
        onAddSignalsToWave={onCovWave}
      />,
    );
    fireEvent.keyDown(screen.getByTestId("coverage-panel"), { key: "Enter" });
    expect(onCovWave).toHaveBeenCalledWith(["top.data"]);

    // 5. BreakpointsPanel (Enter jumps + Delete removes)
    const onBpJump = vi.fn();
    const onBpDelete = vi.fn();
    const bps: BreakpointEntry[] = [
      { id: 1, kind: "line", file: "top.sv", line: 12, enabled: true, hit_count: 0 },
      { id: 2, kind: "line", file: "top.sv", line: 34, enabled: true, hit_count: 1 },
    ];
    const sigs: SignalSummary[] = [];
    render(
      <BreakpointsPanel
        breakpoints={bps}
        activeForces={[]}
        sourceFiles={["top.sv"]}
        signals={sigs}
        onAddBreakpoint={vi.fn()}
        onToggleBreakpoint={vi.fn()}
        onDeleteBreakpoint={onBpDelete}
        onJumpSource={onBpJump}
        onForceSignal={vi.fn()}
        onDepositSignal={vi.fn()}
        onReleaseSignal={vi.fn()}
      />,
    );
    const bpPanel = screen.getByTestId("breakpoints-panel");
    fireEvent.keyDown(bpPanel, { key: "ArrowDown" });
    fireEvent.keyDown(bpPanel, { key: "Enter" });
    expect(onBpJump).toHaveBeenCalledWith("top.sv", 34);
    fireEvent.keyDown(bpPanel, { key: "Delete" });
    expect(onBpDelete).toHaveBeenCalledWith(2);

    // 6. UvmPanel
    const onUvmWave = vi.fn();
    const onUvmTime = vi.fn();
    const uvmReport: UvmReportPayload = {
      schema: "svpp.uvm/1",
      query_time: 80,
      has_uvm_classes: true,
      components: [],
      objections: [],
      ral_registers: [
        { block: "ctrl", name: "CTRL", offset: "0x00", width: 32, access: "RW", desired: "0x0", mirrored: "0x0", hardware: "0x1", mismatch: true, signal_path: "top.ctrl_reg", last_access_time: 65 },
      ],
    };
    render(
      <UvmPanel
        report={uvmReport}
        onRefresh={vi.fn()}
        onAddSignalsToWave={onUvmWave}
        onJumpSignalTime={onUvmTime}
      />,
    );
    fireEvent.keyDown(screen.getByTestId("uvm-panel"), { key: "Enter" });
    expect(onUvmWave).toHaveBeenCalledWith(["top.ctrl_reg"]);
    expect(onUvmTime).toHaveBeenCalledWith("top.ctrl_reg", 65);

    // 7. EvidenceConsole (Diff tab)
    const onDiffJump = vi.fn();
    const diffEvidence: EvidencePacket = {
      schema: "svpp.evidence/1",
      kind: "diff_traces",
      truncated: false,
      summary: "Diverged at 55",
      payload: {
        equivalent: false,
        compared_ports: 1,
        t_div: 55,
        divergences: [{ time: 55, ref_signal: "ref.q", dut_signal: "dut.q", ref_value: "1", dut_value: "0" }],
        x_guard_violations: [],
      },
    };
    render(
      <EvidenceConsole
        evidence={diffEvidence}
        consoleEntries={[]}
        simStdout=""
        onRunDiff={vi.fn()}
        onJumpTime={onDiffJump}
      />,
    );
    fireEvent.click(screen.getByRole("button", { name: /Diff Traces/i }));
    fireEvent.keyDown(screen.getByTestId("evidence-console"), { key: "Enter" });
    expect(onDiffJump).toHaveBeenCalledWith(55);
  });
});
