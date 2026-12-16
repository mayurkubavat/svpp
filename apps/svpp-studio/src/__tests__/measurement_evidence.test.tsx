import { fireEvent, render, screen, waitFor } from "@testing-library/react";
import { afterEach, describe, expect, it, vi } from "vitest";
import { backend, resetMockBackend } from "../backend";
import { CoveragePanel } from "../components/CoveragePanel";
import { PowerPanel } from "../components/PowerPanel";
import { UvmPanel } from "../components/UvmPanel";
import { useStudioStore } from "../store/studioStore";

describe("SVPP-COV, SVPP-POWER, SVPP-UVM / evidence availability", () => {
  afterEach(() => vi.restoreAllMocks());

  it("distinguishes a measured zero from missing coverage, even on legacy totals", async () => {
    const report = await backend.getCoverage();
    report.source = "waveform";
    report.overall_pct = null;
    report.functional_pct = null;
    report.code_coverage = {
      line: { covered: 0, total: 0, pct: 100 },
      branch: { covered: 0, total: 0, pct: null },
      toggle: { covered: 0, total: 8, pct: 0 },
      fsm: { covered: 0, total: 0, pct: null },
    };
    report.covergroups = [];
    report.ucis_available = false;
    render(<CoveragePanel report={report} onRefresh={vi.fn()} />);
    expect(screen.getByTestId("coverage-overall-pill")).toHaveTextContent("Unavailable");
    expect(screen.getByTestId("cov-metric-line")).toHaveTextContent("Unavailable");
    expect(screen.getByTestId("cov-metric-toggle")).toHaveTextContent("0.0% (0/8)");
    expect(screen.getAllByRole("progressbar")).toHaveLength(1);
    expect(screen.getByTestId("coverage-export-ucis")).toBeDisabled();
    expect(screen.getByTestId("coverage-hole-filter")).toBeDisabled();
    expect(screen.queryByText(/100\.0%|0\/0/)).not.toBeInTheDocument();
  });

  it("hides legacy aggregate percentages when every denominator is zero", async () => {
    const report = await backend.getCoverage();
    report.covergroups = [];
    report.overall_pct = 100;
    for (const metric of Object.values(report.code_coverage)) {
      Object.assign(metric, { covered: 0, total: 0, pct: 100 });
    }
    render(<CoveragePanel report={report} onRefresh={vi.fn()} />);
    expect(screen.getByTestId("coverage-overall-pill")).toHaveTextContent("Unavailable");
    expect(screen.queryByRole("progressbar")).not.toBeInTheDocument();
    expect(screen.getByTestId("coverage-export-ucis")).toBeDisabled();
  });

  it("suppresses unavailable UVM data, including keyboard actions on hidden registers", async () => {
    const report = await backend.getUvmReport();
    const jump = vi.fn();
    render(<UvmPanel report={{ ...report, available: false }} onRefresh={vi.fn()} onJumpSignalTime={jump} />);
    expect(screen.getByText("UVM data unavailable")).toBeVisible();
    expect(screen.queryByTestId("uvm-summary-pill")).not.toBeInTheDocument();
    expect(screen.queryByRole("table")).not.toBeInTheDocument();
    fireEvent.keyDown(screen.getByTestId("uvm-panel"), { key: "Enter" });
    expect(jump).not.toHaveBeenCalled();
  });

  it("shows neither a synthetic domain nor a clean result when no UPF data was captured", async () => {
    const report = await backend.getPower();
    render(<PowerPanel report={{ ...report, available: false, lint_available: false }}
      onRefresh={vi.fn()} />);
    expect(screen.getByText("Power data unavailable")).toBeVisible();
    expect(screen.queryByTestId("power-domain-PD_TOP")).not.toBeInTheDocument();
    expect(screen.queryByTestId("power-pst-pill")).not.toBeInTheDocument();
    expect(screen.queryByText(/Zero UPF/)).not.toBeInTheDocument();
  });

  it("requires an actual lint run before showing zero issues", async () => {
    const report = await backend.getPower();
    report.available = true;
    report.lint_findings = [];
    report.active_pst_state = null;
    report.domains[0].supply_net = null;
    report.domains[0].voltage = null;
    const { rerender } = render(<PowerPanel report={report} onRefresh={vi.fn()} />);
    expect(screen.getByText("Power lint unavailable")).toBeVisible();
    expect(screen.queryByText(/Zero UPF/)).not.toBeInTheDocument();
    expect(screen.queryByTestId("power-pst-pill")).not.toBeInTheDocument();
    rerender(<PowerPanel report={{ ...report, lint_available: true }} onRefresh={vi.fn()} />);
    expect(screen.getByText(/Zero UPF/)).toBeVisible();
  });

  it("discards reports from a previous run, even if their requests finish last", async () => {
    const store = useStudioStore.getState;
    resetMockBackend();
    useStudioStore.setState(useStudioStore.getInitialState(), true);
    const late = store().refreshPanels();
    const uvm = store().refreshUvm();
    store().beginRun();
    await Promise.all([late, uvm]);
    expect(store()).toMatchObject({ coverageReport: null, powerReport: null, uvmReport: null });
  });
});

describe("SVPP-EXPORT / native UCIS save", () => {
  it.each([
    ["saved", { saved: true, path: "report.xml" }, "Exported UCIS XML"],
    ["canceled", { saved: false, cancelled: true, path: null }, "Export canceled"],
    ["rejected", { saved: false, path: null }, "Export failed"],
    ["exception", null, "Export failed"],
  ] as const)("reports %s accurately and waits for the picker", async (_, result, message) => {
    const report = await backend.getCoverage();
    const onExportUcis = vi.fn(async () => {
      if (!result) throw new Error("No permission");
      return result;
    });
    render(<CoveragePanel report={report} onRefresh={vi.fn()} onExportUcis={onExportUcis} />);
    const button = screen.getByTestId("coverage-export-ucis");
    fireEvent.click(button);
    expect(button).toBeDisabled();
    expect(screen.queryByText(/Exported UCIS XML/)).not.toBeInTheDocument();
    await waitFor(() => expect(button).toBeEnabled());
    expect(screen.getByTestId("coverage-export-toast")).toHaveTextContent(message);
    if (!result?.saved) expect(screen.queryByText(/Exported UCIS XML/)).not.toBeInTheDocument();
  });
});
