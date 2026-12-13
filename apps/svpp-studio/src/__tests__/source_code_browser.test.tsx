import { fireEvent, render, screen } from "@testing-library/react";
import { describe, expect, it, vi } from "vitest";
import { SourceView } from "../components/SourceView";
import type { CodeTraceResult, SignalSummary, SourceOutlinePayload } from "../types";

const SAMPLE_SIGNALS: SignalSummary[] = [
  {
    name: "rx_flit_seq",
    path: "tb_pcie7_uvm.u_if.rx_flit_seq",
    scope: "tb_pcie7_uvm.u_if",
    width: 8,
    signed: false,
    value_at_c1: "8'h03",
    has_x: false,
    has_z: false,
    watched: true,
    in_cone: false,
  },
  {
    name: "unused_rx_meta",
    path: "tb_pcie7_uvm.u_dut.unused_rx_meta",
    scope: "tb_pcie7_uvm.u_dut",
    width: 1,
    signed: false,
    value_at_c1: "1'b0",
    has_x: false,
    has_z: false,
    watched: false,
    in_cone: false,
  },
];

const SAMPLE_OUTLINE: SourceOutlinePayload = {
  schema: "svpp.source_outline/1",
  attached_root: "/workspace/pcie7",
  files: [
    {
      path: "/workspace/pcie7/tb/pcie7_flit_if.sv",
      name: "pcie7_flit_if.sv",
      dir: "tb",
      line_count: 84,
      units: [
        {
          kind: "interface",
          name: "pcie7_flit_if",
          line: 8,
          end_line: 84,
          instance_scopes: ["tb_pcie7_uvm.u_if"],
          signals: [{ name: "rx_flit_seq", direction: "internal", line: 21 }],
        },
      ],
    },
    {
      path: "/workspace/pcie7/rtl/pcie7_ep_top.sv",
      name: "pcie7_ep_top.sv",
      dir: "rtl",
      line_count: 327,
      units: [
        {
          kind: "module",
          name: "pcie7_ep_top",
          line: 7,
          end_line: 327,
          instance_scopes: ["tb_pcie7_uvm.u_dut"],
          signals: [{ name: "rx_flit_seq", direction: "input", line: 23 }],
        },
      ],
    },
  ],
  scope_bindings: {},
};

describe("svSource Code Browser & In-Code Tracing", () => {
  it("renders empty-state Attach RTL Folder and Filelist actions when no source is attached", () => {
    const onAttachSources = vi.fn();
    render(
      <SourceView
        file={null}
        text=""
        focusLine={1}
        sourceFiles={[]}
        causalSignals={[]}
        liveSignals={SAMPLE_SIGNALS}
        c1={164983}
        onSelectFile={vi.fn()}
        onAttachSources={onAttachSources}
      />,
    );

    expect(screen.getByTestId("source-empty-attach")).toBeInTheDocument();
    fireEvent.click(screen.getByRole("button", { name: "Attach RTL Folder…" }));
    expect(onAttachSources).toHaveBeenCalledWith("folder");
    fireEvent.click(screen.getByRole("button", { name: "Attach Filelist (.f) / File…" }));
    expect(onAttachSources).toHaveBeenCalledWith("file");
  });

  it("renders filterable Code Browser sidebar and jumps to unit/signal locations", () => {
    const onJumpBranch = vi.fn();
    render(
      <SourceView
        file="/workspace/pcie7/rtl/pcie7_ep_top.sv"
        text={"module pcie7_ep_top;\n  input logic [7:0] rx_flit_seq;\nendmodule\n"}
        focusLine={2}
        sourceFiles={[
          "/workspace/pcie7/tb/pcie7_flit_if.sv",
          "/workspace/pcie7/rtl/pcie7_ep_top.sv",
        ]}
        sourceOutline={SAMPLE_OUTLINE}
        causalSignals={[]}
        liveSignals={SAMPLE_SIGNALS}
        c1={164983}
        onSelectFile={vi.fn()}
        onJumpBranch={onJumpBranch}
      />,
    );

    expect(screen.getByTestId("source-code-browser")).toBeInTheDocument();
    const filter = screen.getByTestId("source-browser-filter");
    fireEvent.change(filter, { target: { value: "pcie7_flit_if" } });
    fireEvent.click(screen.getByRole("button", { name: /^if\s*pcie7_flit_if$/i }));
    expect(onJumpBranch).toHaveBeenCalledWith("/workspace/pcie7/tb/pcie7_flit_if.sv", 8);
  });

  it("invokes Drivers, Loads, and Decl symbol trace actions and navigates trace strip hits", () => {
    const onTraceCodeSymbol = vi.fn();
    const onJumpBranch = vi.fn();
    const onClearCodeTrace = vi.fn();
    const trace: CodeTraceResult = {
      schema: "svpp.code_trace/1",
      action: "loads",
      symbol: "rx_flit_seq",
      resolved_signal: "tb_pcie7_uvm.u_if.rx_flit_seq",
      value_at_time: "8'h03",
      query_time: 164983,
      count: 2,
      declaration: null,
      hits: [
        {
          kind: "port_conn",
          signal: "tb_pcie7_uvm.u_if.rx_flit_seq",
          target_signal: "tb_pcie7_uvm.u_dut.rx_flit_seq",
          process_kind: "port->u_dut",
          file: "/workspace/pcie7/tb/tb_pcie7_uvm.sv",
          line: 25,
          snippet: ".rx_flit_seq (u_if.rx_flit_seq),",
          value: "8'h03",
          last_change_time: 135000,
          has_x: false,
          has_z: false,
        },
        {
          kind: "load",
          signal: "tb_pcie7_uvm.u_if.rx_flit_seq",
          target_signal: "tb_pcie7_uvm.u_dut.unused_rx_meta",
          process_kind: "assign",
          file: "/workspace/pcie7/rtl/pcie7_ep_top.sv",
          line: 56,
          snippet: "assign unused_rx_meta = (^rx_flit_seq);",
          value: "1'b0",
          last_change_time: 135000,
          has_x: false,
          has_z: false,
        },
      ],
    };

    render(
      <SourceView
        file="/workspace/pcie7/tb/pcie7_flit_if.sv"
        text={"interface pcie7_flit_if;\n  logic [7:0] rx_flit_seq;\nendinterface\n"}
        focusLine={2}
        sourceFiles={["/workspace/pcie7/tb/pcie7_flit_if.sv"]}
        codeTrace={trace}
        causalSignals={[]}
        liveSignals={SAMPLE_SIGNALS}
        c1={164983}
        onSelectFile={vi.fn()}
        onJumpBranch={onJumpBranch}
        onTraceCodeSymbol={onTraceCodeSymbol}
        onClearCodeTrace={onClearCodeTrace}
      />,
    );

    fireEvent.click(screen.getByTestId("source-trace-drivers-btn"));
    expect(onTraceCodeSymbol).toHaveBeenCalledWith(
      "drivers",
      "rx_flit_seq",
      "/workspace/pcie7/tb/pcie7_flit_if.sv",
      2,
    );

    fireEvent.click(screen.getByTestId("source-trace-loads-btn"));
    expect(onTraceCodeSymbol).toHaveBeenCalledWith(
      "loads",
      "rx_flit_seq",
      "/workspace/pcie7/tb/pcie7_flit_if.sv",
      2,
    );

    fireEvent.click(screen.getByTestId("source-go-decl-btn"));
    expect(onTraceCodeSymbol).toHaveBeenCalledWith(
      "declaration",
      "rx_flit_seq",
      "/workspace/pcie7/tb/pcie7_flit_if.sv",
      2,
    );

    expect(screen.getByTestId("source-trace-strip")).toBeInTheDocument();
    fireEvent.click(screen.getByTestId("source-trace-hit-1"));
    expect(onJumpBranch).toHaveBeenCalledWith("/workspace/pcie7/rtl/pcie7_ep_top.sv", 56);

    fireEvent.click(screen.getByRole("button", { name: "Close trace results" }));
    expect(onClearCodeTrace).toHaveBeenCalled();
  });
});
