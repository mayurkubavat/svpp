// Cross-pane ContextBar & toolbar: Demo picker, File/Sim quick loader,
// Zoom/Fit controls, C1/C2/Δt cursor metrics, Radix selector, and Layout presets.

import { useState } from "react";
import type { DemoKey, LayoutPreset, Radix, WorkspaceSummary } from "../types";

export function ContextBar({
  workspace,
  radix,
  layoutPreset,
  onLoadDemo,
  onLoadFile,
  onPickFile,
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
  onLoadDemo: (demo: DemoKey) => void;
  onLoadFile: (path: string, maxTime?: number) => void;
  onPickFile: () => void;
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
