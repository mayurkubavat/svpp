// Cross-pane ContextBar & toolbar: Demo picker, File/Sim quick loader,
// Live Sim Transport Bar (Reset, Step Δ, Step Time, Run +50t, Run End),
// What-If Force Probe trigger, Zoom/Fit controls, C1/C2/Δt cursor metrics, Radix selector, and Layout presets.

import { useState } from "react";
import type { DemoKey, LayoutPreset, Radix, SimControlAction, WorkspaceSummary } from "../types";

export function ContextBar({
  workspace,
  radix,
  layoutPreset,
  simBusy,
  onLoadDemo,
  onLoadFile,
  onPickFile,
  onSimControl,
  onOpenWhatIf,
  onZoomIn,
  onZoomOut,
  onFitAll,
  onRadixChange,
  onLayoutChange,
  onOpenDiff,
}: {
  workspace: WorkspaceSummary | null;
  radix: Radix;
  layoutPreset: LayoutPreset;
  simBusy: boolean;
  onLoadDemo: (demo: DemoKey) => void;
  onLoadFile: (path: string, maxTime?: number) => void;
  onPickFile: () => void;
  onSimControl: (action: SimControlAction, ticks?: number) => void;
  onOpenWhatIf: () => void;
  onZoomIn: () => void;
  onZoomOut: () => void;
  onFitAll: () => void;
  onRadixChange: (r: Radix) => void;
  onLayoutChange: (p: LayoutPreset) => void;
  onOpenDiff: () => void;
}) {
  const [pathInput, setPathInput] = useState("");
  const vp = workspace?.ui_state.viewport;
  const c1 = vp?.cursor_primary ?? null;
  const c2 = vp?.cursor_secondary ?? null;
  const delta = c1 !== null && c2 !== null ? Math.abs(c1 - c2) : null;
  const sim = workspace?.sim_control;
  const simAvailable = !!sim?.available;

  return (
    <div className="toolrow" role="toolbar" aria-label="Workbench controls">
      <label className="field small">
        <span className="muted">Demo</span>
        <select
          aria-label="Select built-in demo"
          value={(workspace?.demo_key as DemoKey) ?? "x-origin"}
          onChange={(e) => onLoadDemo(e.target.value as DemoKey)}
        >
          <option value="x-origin">X-Origin Pipeline Bug</option>
          <option value="counter">4-bit Sync Counter</option>
          <option value="tristate">Tri-State Bus</option>
        </select>
      </label>

      <form
        className="open-inline-form"
        onSubmit={(e) => {
          e.preventDefault();
          if (pathInput.trim()) onLoadFile(pathInput.trim());
        }}
      >
        <input
          className="tool-input mono small"
          placeholder="Open .sv / .vcd / .fst path…"
          aria-label="Open file path"
          value={pathInput}
          onChange={(e) => setPathInput(e.target.value)}
        />
        <button type="submit" className="btn small" disabled={!pathInput.trim()}>
          Load
        </button>
        <button
          type="button"
          className="btn small"
          onClick={onPickFile}
          title="Open native macOS file picker (Cmd+O)"
        >
          Browse…
        </button>
      </form>

      <span className="vsep" />

      <div
        className="btn-group sim-transport"
        role="group"
        aria-label="Simulation transport"
        data-testid="sim-transport"
      >
        <button
          type="button"
          className="btn small"
          disabled={!simAvailable || simBusy}
          onClick={() => onSimControl("reset")}
          title="Reset live simulator to t=0"
        >
          Reset
        </button>
        <button
          type="button"
          className="btn small"
          disabled={!simAvailable || simBusy || !!sim?.finished}
          onClick={() => onSimControl("step_delta")}
          title="Advance by one IEEE 1800 delta cycle"
        >
          Step Δ
        </button>
        <button
          type="button"
          className="btn small"
          disabled={!simAvailable || simBusy || !!sim?.finished}
          onClick={() => onSimControl("step_time")}
          title="Advance to next simulation timestamp"
        >
          Step Time
        </button>
        <button
          type="button"
          className="btn small"
          disabled={!simAvailable || simBusy || !!sim?.finished}
          onClick={() => onSimControl("run_ticks", 50)}
          title="Run live simulator +50 ticks"
        >
          Run +50t
        </button>
        <button
          type="button"
          className="btn small"
          disabled={!simAvailable || simBusy || !!sim?.finished}
          onClick={() => onSimControl("run_to_end")}
          title="Run live simulator to $finish or max_time"
        >
          Run to End
        </button>
        {simAvailable && sim && (
          <span
            className="sim-clock-pill mono small"
            title={`Live Simulator (${sim.backend}) · status: ${sim.stop_reason}`}
            data-testid="sim-clock-pill"
          >
            t={sim.time} · Δ{sim.delta_count}
          </span>
        )}
      </div>

      <button
        type="button"
        className="btn small active"
        disabled={!simAvailable}
        onClick={onOpenWhatIf}
        title="Run zero-side-effect counterfactual what_if force probe"
      >
        What-If
      </button>

      <span className="vsep" />

      <div className="btn-group" role="group" aria-label="Waveform zoom">
        <button type="button" className="btn small" onClick={onZoomIn} title="Zoom in (+)">
          Zoom +
        </button>
        <button type="button" className="btn small" onClick={onZoomOut} title="Zoom out (-)">
          Zoom −
        </button>
        <button type="button" className="btn small" onClick={onFitAll} title="Fit full trace (F)">
          Fit
        </button>
      </div>

      <label className="field small" style={{ marginLeft: 6 }}>
        <span className="muted">Radix</span>
        <select
          aria-label="Waveform value radix"
          value={radix}
          onChange={(e) => onRadixChange(e.target.value as Radix)}
        >
          <option value="hex">Hex</option>
          <option value="bin">Bin</option>
          <option value="dec">Dec</option>
          <option value="signed">Signed</option>
        </select>
      </label>

      <button
        type="button"
        className="btn small"
        onClick={onOpenDiff}
        title="Compare Reference vs DUT trace (Seam 5 diff_traces)"
      >
        Diff Traces
      </button>

      <span className="spacer" />

      <div className="cursor-metrics mono small" aria-label="Cursor measurements">
        <span className="cursor-pill c1">C1: {c1 ?? "—"}</span>
        <span className="cursor-pill c2">C2: {c2 ?? "—"}</span>
        {delta !== null && <span className="cursor-pill dt">Δt: {delta}</span>}
      </div>

      <span className="vsep" />

      <div className="layout-pills" role="group" aria-label="Layout preset">
        {(
          [
            ["debug", "Debug"],
            ["wave-source", "Wave+Source"],
            ["full", "Full"],
          ] as [LayoutPreset, string][]
        ).map(([key, label]) => (
          <button
            key={key}
            type="button"
            className={`btn small ${layoutPreset === key ? "active" : ""}`}
            onClick={() => onLayoutChange(key)}
          >
            {label}
          </button>
        ))}
      </div>
    </div>
  );
}
