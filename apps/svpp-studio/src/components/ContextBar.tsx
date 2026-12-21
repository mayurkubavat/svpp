// Icon-First Apple-Style Segmented Toolbar Groups (rendered inline inside the
// unified single top toolbar):
//   - Design/File group (Demo picker, Open .sv/.vcd/.fst)
//   - Sim Control segmented group (Reset, Step Δ, Step Time, Run +50t, Run to End, Stop/Pause)
//   - Live Time/Delta & Cursor pills
//   - Waveform View segmented group (Zoom In, Zoom Out, Fit All, Diff Traces, Save/Load .svppw)
//   - Debug & Feature Panel group (Radix, What-If/Force, Breakpoints, Coverage, Power, Assertions, Diagnostics)

import { useRef } from "react";
import {
  AssertionsIcon,
  BreakpointIcon,
  CoverageIcon,
  DiagnosticsIcon,
  DiffIcon,
  FastForwardIcon,
  FitAllIcon,
  FolderOpenIcon,
  LoadLayoutIcon,
  PlayIcon,
  PowerIcon,
  ResetIcon,
  SaveLayoutIcon,
  StepDeltaIcon,
  StepTimeIcon,
  StopPauseIcon,
  WhatIfIcon,
  ZoomInIcon,
  ZoomOutIcon,
} from "./Icons";
import type { DemoKey, Radix, SimControlAction, WorkspaceSummary } from "../types";

/**
 * Top segmented workbench toolbar providing demo/file loading, simulator
 * step/run controls, cursor readouts, zoom controls, radix selector, and panel shortcuts.
 */
export function ContextBar({
  workspace,
  radix,
  simBusy,
  activeDockPanel,
  breakpointCount = 0,
  diagnosticErrorCount = 0,
  assertionFailCount = 0,
  onInspectFailure,
  onLoadDemo,
  onPickFile,
  onSimControl,
  onOpenWhatIf,
  onZoomIn,
  onZoomOut,
  onFitAll,
  onRadixChange,
  onOpenDiff,
  onSaveLayout,
  onLoadLayoutJson,
  onOpenPanel,
}: {
  workspace: WorkspaceSummary | null;
  radix: Radix;
  simBusy: boolean;
  activeDockPanel?: string | null;
  breakpointCount?: number;
  diagnosticErrorCount?: number;
  assertionFailCount?: number;
  onInspectFailure?: () => void;
  onLoadDemo: (demo: DemoKey) => void;
  onPickFile: () => void;
  onSimControl: (action: SimControlAction, ticks?: number) => void;
  onOpenWhatIf: () => void;
  onZoomIn: () => void;
  onZoomOut: () => void;
  onFitAll: () => void;
  onRadixChange: (r: Radix) => void;
  onOpenDiff: () => void;
  onSaveLayout: () => void;
  onLoadLayoutJson: (jsonText: string) => void;
  onOpenPanel: (panelKey: string) => void;
}) {
  const layoutFileRef = useRef<HTMLInputElement>(null);
  const vp = workspace?.ui_state.viewport;
  const c1 = vp?.cursor_primary ?? null;
  const c2 = vp?.cursor_secondary ?? null;
  const delta = c1 !== null && c2 !== null ? Math.abs(c1 - c2) : null;
  const sim = workspace?.sim_control;
  const simAvailable = !!sim?.available;
  const limited = sim?.stop_reason === "time_limit" && !sim.finished;
  const paused = sim?.stop_reason === "step_complete" && !sim.finished;

  return (
    <>
      {/* 1. Design / File Group */}
      <div className="seg-group" role="group" aria-label="Design and file" data-testid="file-toolbar-group">
        <select
          className="seg-select small"
          aria-label="Select built-in demo"
          data-testid="tb-demo-select"
          title="Switch built-in SystemVerilog demo"
          value={(workspace?.demo_key as DemoKey) ?? "x-origin"}
          onChange={(e) => onLoadDemo(e.target.value as DemoKey)}
        >
          <option value="x-origin">X-Origin Pipe</option>
          <option value="counter">Sync Counter</option>
          <option value="tristate">Tri-State Bus</option>
        </select>
        <button
          type="button"
          className="ico-btn"
          aria-label="Open SV / VCD / FST"
          data-testid="tb-open-file"
          title="Open SV / VCD / FST (⌘O)"
          onClick={onPickFile}
        >
          <FolderOpenIcon />
        </button>
      </div>

      {/* 2. Sim Transport Segmented Group */}
      <div
        className="seg-group sim-transport"
        role="group"
        aria-label="Simulation transport"
        data-testid="sim-transport"
      >
        <button
          type="button"
          className="ico-btn"
          aria-label="Reset"
          data-testid="tb-sim-reset"
          disabled={!simAvailable || simBusy}
          onClick={() => onSimControl("reset")}
          title="Reset Simulation to t=0 (R)"
        >
          <ResetIcon />
        </button>
        <button
          type="button"
          className="ico-btn"
          aria-label="Step Δ"
          data-testid="tb-sim-step-delta"
          disabled={!simAvailable || simBusy || !!sim?.finished}
          onClick={() => onSimControl("step_delta")}
          title="Step Delta Cycle (F7)"
        >
          <StepDeltaIcon />
        </button>
        <button
          type="button"
          className="ico-btn"
          aria-label="Step Time"
          data-testid="tb-sim-step-time"
          disabled={!simAvailable || simBusy || !!sim?.finished}
          onClick={() => onSimControl("step_time")}
          title="Step Next Simulation Timestamp (F8)"
        >
          <StepTimeIcon />
        </button>
        <button
          type="button"
          className="ico-btn ico-indigo"
          aria-label="Run +50t"
          data-testid="tb-sim-run-50"
          disabled={!simAvailable || simBusy || !!sim?.finished}
          onClick={() => onSimControl("run_ticks", 50)}
          title="Run Live Simulator +50t (F5)"
        >
          <PlayIcon />
        </button>
        <button
          type="button"
          className="ico-btn"
          aria-label="Run to End"
          data-testid="tb-sim-run-end"
          disabled={!simAvailable || simBusy || !!sim?.finished}
          onClick={() => onSimControl("run_to_end")}
          title="Run to End / $finish (⇧F5)"
        >
          <FastForwardIcon />
        </button>
        <button
          type="button"
          className="ico-btn"
          aria-label="Stop / Pause"
          data-testid="tb-sim-stop"
          disabled={!simAvailable}
          onClick={() => onSimControl("stop")}
          title="Stop / Pause Simulation (⇧F6)"
        >
          <StopPauseIcon />
        </button>
      </div>

      {/* Live Sim Time/Delta Pill */}
      {simAvailable && sim && (
        <span
          className="sim-clock-pill mono small"
          title={limited
            ? "Incomplete run. Run to End continues a preview. Explicit simulation limits still apply."
            : paused ? "Simulation paused. Choose Run to End to continue."
            : `Live Simulator (${sim.backend}) · status: ${sim.stop_reason}`}
          data-testid="sim-clock-pill"
        >
          {limited && <strong className="sim-limit">Incomplete · Time limit</strong>}
          {paused && <strong className="sim-limit">Paused</strong>}
          t={sim.time} · Δ{sim.delta_count}
        </span>
      )}

      {/* 3. Waveform View Segmented Group */}
      <div className="seg-group" role="group" aria-label="Waveform view" data-testid="wave-toolbar-group">
        <button
          type="button"
          className="ico-btn"
          aria-label="Zoom In"
          data-testid="tb-zoom-in"
          onClick={onZoomIn}
          title="Zoom In (+)"
        >
          <ZoomInIcon />
        </button>
        <button
          type="button"
          className="ico-btn"
          aria-label="Zoom Out"
          data-testid="tb-zoom-out"
          onClick={onZoomOut}
          title="Zoom Out (-)"
        >
          <ZoomOutIcon />
        </button>
        <button
          type="button"
          className="ico-btn"
          aria-label="Fit All"
          data-testid="tb-zoom-fit"
          onClick={onFitAll}
          title="Fit Full Trace (F)"
        >
          <FitAllIcon />
        </button>
        <button
          type="button"
          className="ico-btn"
          aria-label="Diff Traces"
          data-testid="tb-diff-traces"
          onClick={onOpenDiff}
          title="Compare Reference vs DUT Trace (D)"
        >
          <DiffIcon />
        </button>
        <button
          type="button"
          className="ico-btn"
          aria-label="Save Waveform Layout"
          data-testid="tb-save-layout"
          onClick={onSaveLayout}
          title="Save .svppw Waveform Layout (⌘S)"
        >
          <SaveLayoutIcon />
        </button>
        <button
          type="button"
          className="ico-btn"
          aria-label="Load Waveform Layout"
          data-testid="tb-load-layout"
          onClick={() => layoutFileRef.current?.click()}
          title="Load .svppw Waveform Layout"
        >
          <LoadLayoutIcon />
        </button>
        <input
          ref={layoutFileRef}
          type="file"
          accept=".svppw,.json"
          aria-label="Upload .svppw layout file"
          data-testid="svppw-file-input"
          style={{ display: "none" }}
          onChange={(e) => {
            const file = e.target.files?.[0];
            if (!file) return;
            const reader = new FileReader();
            reader.onload = () => {
              if (typeof reader.result === "string") {
                onLoadLayoutJson(reader.result);
              }
            };
            reader.readAsText(file);
            e.target.value = "";
          }}
        />
      </div>

      {/* 4. Debug & Analysis Segmented Group */}
      <div className="seg-group" role="group" aria-label="Debug and analysis" data-testid="debug-toolbar-group">
        <select
          className="seg-select mono small"
          aria-label="Waveform value radix"
          data-testid="tb-radix-select"
          title="Global Waveform Radix (Hex / Dec / Bin / Signed / ASCII)"
          value={radix}
          onChange={(e) => onRadixChange(e.target.value as Radix)}
        >
          <option value="hex">Hex</option>
          <option value="dec">Dec</option>
          <option value="bin">Bin</option>
          <option value="signed">Signed</option>
          <option value="ascii">ASCII</option>
        </select>
        <button
          type="button"
          className="ico-btn ico-indigo"
          aria-label="What-If & Force"
          data-testid="tb-whatif"
          disabled={!simAvailable}
          onClick={onOpenWhatIf}
          title="What-If Probe & Signal Force / Release (W)"
        >
          <WhatIfIcon />
        </button>
        <button
          type="button"
          className={`ico-btn ${activeDockPanel === "breakpoints" ? "ico-active" : ""}`}
          aria-label="Breakpoints"
          data-testid="tb-breakpoints"
          onClick={() => onOpenPanel("breakpoints")}
          title={`Breakpoints & Watchpoints (B)${breakpointCount > 0 ? ` · ${breakpointCount} active` : ""}`}
        >
          <BreakpointIcon />
          {breakpointCount > 0 && <span className="ico-badge">{breakpointCount}</span>}
        </button>
      </div>

      {/* 5. Dedicated Feature Panels Segmented Group */}
      <div className="seg-group" role="group" aria-label="Verification panels" data-testid="panels-toolbar-group">
        <button
          type="button"
          className={`ico-btn ${activeDockPanel === "coverage" ? "ico-active" : ""}`}
          aria-label="Coverage Panel"
          data-testid="tb-panel-coverage"
          onClick={() => onOpenPanel("coverage")}
          title="RTL Code Coverage & UCIS Panel"
        >
          <CoverageIcon />
        </button>
        <button
          type="button"
          className={`ico-btn ico-amber ${activeDockPanel === "power" ? "ico-active" : ""}`}
          aria-label="Power Panel"
          data-testid="tb-panel-power"
          onClick={() => onOpenPanel("power")}
          title="UPF 3.1 Power Domains, Retention & Lint"
        >
          <PowerIcon />
        </button>
        <button
          type="button"
          className={`ico-btn ${assertionFailCount > 0 ? "ico-danger" : "ico-emerald"} ${activeDockPanel === "assertions" ? "ico-active" : ""}`}
          aria-label="Assertions Panel"
          data-testid="tb-panel-assertions"
          onClick={() => onOpenPanel("assertions")}
          title={`SVA Assertions & Cover Monitor${assertionFailCount > 0 ? ` (${assertionFailCount} failing)` : ""}`}
        >
          <AssertionsIcon />
          {assertionFailCount > 0 && !onInspectFailure && (
            <span className="ico-badge ico-badge-err">{assertionFailCount}</span>
          )}
        </button>
        {assertionFailCount > 0 && onInspectFailure && (
          <button
            type="button"
            className="inspect-failure small"
            data-testid="tb-inspect-failure"
            disabled={simBusy}
            aria-label={`Inspect first failure (${assertionFailCount} failed)`}
            title="Inspect first failure in svWave and svSource"
            onClick={() => onInspectFailure()}
          >
            {assertionFailCount} failed <span aria-hidden="true">↗</span>
          </button>
        )}
        <button
          type="button"
          className={`ico-btn ${diagnosticErrorCount > 0 ? "ico-danger" : ""} ${activeDockPanel === "diagnostics" ? "ico-active" : ""}`}
          aria-label="Diagnostics Panel"
          data-testid="tb-panel-diagnostics"
          onClick={() => onOpenPanel("diagnostics")}
          title={`Compiler Diagnostics & SARIF (${diagnosticErrorCount} errors)`}
        >
          <DiagnosticsIcon />
          {diagnosticErrorCount > 0 && (
            <span className="ico-badge ico-badge-err">{diagnosticErrorCount}</span>
          )}
        </button>
      </div>

      {/* Compact Cursor Readout Pills */}
      <div className="cursor-metrics mono small" aria-label="Cursor measurements">
        <span className="cursor-pill c1" data-testid="cursor-c1-pill">
          C1:{c1 ?? "—"}
        </span>
        {c2 !== null && (
          <span className="cursor-pill c2" data-testid="cursor-c2-pill">
            C2:{c2}
          </span>
        )}
        {delta !== null && (
          <span className="cursor-pill dt" data-testid="cursor-dt-pill">
            Δ:{delta}
          </span>
        )}
      </div>
    </>
  );
}
