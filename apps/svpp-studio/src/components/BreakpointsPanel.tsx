// Dedicated Breakpoints & Live Forces Panel:
// - Add / enable-disable / delete Line (`file:line`), Signal-Watch (`signal` / `signal == val`),
//   and Time (`@time`) breakpoints
// - Live Force / Release / Deposit quick manager

import { useState } from "react";
import { useListKeyboardNav } from "../hooks/useListKeyboardNav";
import { PlusIcon, TrashIcon } from "./Icons";
import type {
  ActiveForceEntry,
  BreakpointEntry,
  BreakpointKind,
  SignalSummary,
} from "../types";

/**
 * Breakpoints & Live Forces panel (`svDebug`) managing line, signal-watch,
 * and time breakpoints alongside active IEEE 1800 force/deposit/release controls.
 */
export function BreakpointsPanel({
  breakpoints,
  activeForces,
  simAvailable = false,
  sourceFiles,
  signals,
  onAddBreakpoint,
  onToggleBreakpoint,
  onDeleteBreakpoint,
  onJumpSource,
  onForceSignal,
  onDepositSignal,
  onReleaseSignal,
}: {
  breakpoints: BreakpointEntry[];
  activeForces: ActiveForceEntry[];
  simAvailable?: boolean;
  sourceFiles: string[];
  signals: SignalSummary[];
  onAddBreakpoint: (bp: {
    kind: BreakpointKind;
    file?: string;
    line?: number;
    signal?: string;
    condition_value?: string;
    time?: number;
  }) => void;
  onToggleBreakpoint: (id: number) => void;
  onDeleteBreakpoint: (id: number) => void;
  onJumpSource: (file: string, line: number) => void;
  onForceSignal: (path: string, value: string) => void;
  onDepositSignal: (path: string, value: string) => void;
  onReleaseSignal: (path: string) => void;
}) {
  const [bpKind, setBpKind] = useState<BreakpointKind>("line");
  const [bpFile, setBpFile] = useState(sourceFiles[0] ?? "demo/x_origin_pipe.sv");
  const [bpLine, setBpLine] = useState("15");
  const [bpSignal, setBpSignal] = useState(signals[0]?.path ?? "x_origin_pipe.data_out");
  const [bpCondVal, setBpCondVal] = useState("");
  const [bpTime, setBpTime] = useState("50");

  const [selectedForce, setForcePath] = useState("");
  const forcePath = signals.some(s => s.path === selectedForce) ? selectedForce : signals[0]?.path ?? "";
  const [forceVal, setForceVal] = useState("8'h00");

  const handleAddBp = (e: React.FormEvent) => {
    e.preventDefault();
    if (bpKind === "line") {
      const ln = Number.parseInt(bpLine, 10);
      if (!Number.isFinite(ln) || ln <= 0) return;
      onAddBreakpoint({ kind: "line", file: bpFile || sourceFiles[0] || "design.sv", line: ln });
    } else if (bpKind === "signal") {
      const sig = bpSignal.trim() || signals[0]?.path;
      if (!sig) return;
      onAddBreakpoint({
        kind: "signal",
        signal: sig,
        condition_value: bpCondVal.trim() || undefined,
      });
    } else {
      const t = Number.parseInt(bpTime, 10);
      if (!Number.isFinite(t) || t < 0) return;
      onAddBreakpoint({ kind: "time", time: t });
    }
  };

  const { activeIdx, setActiveIdx, onKeyDown } = useListKeyboardNav({
    items: breakpoints,
    onActivate: (bp) => {
      if (bp.kind === "line" && bp.file && bp.line) {
        onJumpSource(bp.file, bp.line);
      } else {
        onToggleBreakpoint(bp.id);
      }
    },
  });

  return (
    <div
      className="pane-column feature-panel"
      data-testid="breakpoints-panel"
      tabIndex={0}
      onKeyDown={(e) => {
        onKeyDown(e);
        const tag = (e.target as HTMLElement | null)?.tagName;
        if (tag === "INPUT" || tag === "TEXTAREA" || tag === "SELECT") return;
        if ((e.key === "Delete" || e.key === "Backspace") && breakpoints[activeIdx]) {
          e.preventDefault();
          onDeleteBreakpoint(breakpoints[activeIdx].id);
        }
      }}
    >
      <div className="pane-bar">
        <span className="strong small">Breakpoints &amp; Forces</span>
        <span className="status-pill mono small">{breakpoints.length} bp</span>
        <span className="status-pill mono small">{activeForces.length} forced</span>
      </div>

      <div className="pane-body feature-panel-body">
        <section className="panel-section" aria-label="Add breakpoint">
          <div className="panel-section-title small strong">Add Breakpoint / Watchpoint</div>
          <form className="bp-add-form small" onSubmit={handleAddBp}>
            <select
              aria-label="Breakpoint kind"
              data-testid="bp-kind-select"
              value={bpKind}
              onChange={(e) => setBpKind(e.target.value as BreakpointKind)}
            >
              <option value="line">Line (file:line)</option>
              <option value="signal">Signal Watch</option>
              <option value="time">Time (@t)</option>
            </select>

            {bpKind === "line" && (
              <>
                <input
                  className="tool-input mono small"
                  aria-label="Breakpoint file"
                  placeholder="file.sv"
                  value={bpFile}
                  onChange={(e) => setBpFile(e.target.value)}
                />
                <input
                  type="number"
                  min={1}
                  className="tool-input mono small bp-num-input"
                  aria-label="Breakpoint line"
                  data-testid="bp-line-input"
                  value={bpLine}
                  onChange={(e) => setBpLine(e.target.value)}
                />
              </>
            )}

            {bpKind === "signal" && (
              <>
                <select
                  className="mono small"
                  aria-label="Breakpoint signal"
                  data-testid="bp-signal-select"
                  value={bpSignal}
                  onChange={(e) => setBpSignal(e.target.value)}
                >
                  {signals.map((s) => (
                    <option key={s.path} value={s.path}>
                      {s.path}
                    </option>
                  ))}
                </select>
                <input
                  className="tool-input mono small"
                  aria-label="Breakpoint condition value"
                  data-testid="bp-cond-input"
                  placeholder="optional == val (e.g. 8'hff)"
                  value={bpCondVal}
                  onChange={(e) => setBpCondVal(e.target.value)}
                />
              </>
            )}

            {bpKind === "time" && (
              <input
                type="number"
                min={0}
                className="tool-input mono small bp-num-input"
                aria-label="Breakpoint timestamp"
                data-testid="bp-time-input"
                value={bpTime}
                onChange={(e) => setBpTime(e.target.value)}
              />
            )}

            <button
              type="submit"
              className="btn small icon-label-btn"
              data-testid="bp-add-submit"
            >
              <PlusIcon size={12} />
              <span>Add</span>
            </button>
          </form>

          {breakpoints.length === 0 ? (
            <p className="empty small">No breakpoints configured.</p>
          ) : (
            <table className="apps-table mono small" aria-label="Configured breakpoints">
              <thead>
                <tr>
                  <th>On</th>
                  <th>Kind</th>
                  <th>Target</th>
                  <th>Hits</th>
                  <th />
                </tr>
              </thead>
              <tbody>
                {breakpoints.map((bp, idx) => (
                  <tr
                    key={bp.id}
                    data-testid={`bp-row-${bp.id}`}
                    data-kbd-active={idx === activeIdx ? "true" : undefined}
                    className={idx === activeIdx ? "kbd-row-active" : undefined}
                    onClick={() => setActiveIdx(idx)}
                  >
                    <td>
                      <input
                        type="checkbox"
                        checked={bp.enabled}
                        aria-label={`Toggle breakpoint ${bp.id}`}
                        data-testid={`bp-toggle-${bp.id}`}
                        onChange={() => onToggleBreakpoint(bp.id)}
                      />
                    </td>
                    <td>{bp.kind}</td>
                    <td>
                      {bp.kind === "line" && bp.file && bp.line ? (
                        <button
                          type="button"
                          className="link mono small"
                          onClick={() => onJumpSource(bp.file!, bp.line!)}
                        >
                          {bp.file}:{bp.line}
                        </button>
                      ) : bp.kind === "signal" ? (
                        <span>
                          {bp.signal}
                          {bp.condition_value ? ` == ${bp.condition_value}` : " (any change)"}
                        </span>
                      ) : (
                        <span>@{bp.time ?? 0}</span>
                      )}
                    </td>
                    <td>{bp.hit_count}</td>
                    <td>
                      <button
                        type="button"
                        className="ico-btn-bare"
                        aria-label={`Delete breakpoint ${bp.id}`}
                        data-testid={`bp-delete-${bp.id}`}
                        onClick={() => onDeleteBreakpoint(bp.id)}
                      >
                        <TrashIcon size={13} />
                      </button>
                    </td>
                  </tr>
                ))}
              </tbody>
            </table>
          )}
        </section>

        <section className="panel-section" aria-label="Live signal forces">
          <div className="panel-section-title small strong">
            Live Signal Force / Deposit ({activeForces.length} active)
          </div>
          {!simAvailable && <p className="empty small">Open a design in the live simulator to change signal values.</p>}
          <div className="bp-add-form small">
            <select
              className="mono small"
              aria-label="Force target signal"
              data-testid="bp-force-signal"
              value={forcePath}
              onChange={(e) => setForcePath(e.target.value)}
            >
              {signals.map((s) => (
                <option key={s.path} value={s.path}>
                  {s.path}
                </option>
              ))}
            </select>
            <input
              className="tool-input mono small"
              aria-label="Force value literal"
              data-testid="bp-force-value"
              placeholder="e.g. 8'h00, 1'b1"
              value={forceVal}
              onChange={(e) => setForceVal(e.target.value)}
            />
            <button
              type="button"
              className="btn small"
              data-testid="bp-force-apply"
              disabled={!simAvailable || !forcePath || !forceVal.trim()}
              onClick={() => forcePath && forceVal.trim() && onForceSignal(forcePath, forceVal.trim())}
            >
              Force
            </button>
            <button
              type="button"
              className="btn small"
              data-testid="bp-deposit-apply"
              disabled={!simAvailable || !forcePath || !forceVal.trim()}
              onClick={() => forcePath && forceVal.trim() && onDepositSignal(forcePath, forceVal.trim())}
            >
              Deposit
            </button>
          </div>

          {activeForces.length === 0 ? (
            <p className="empty small">No active signal forces.</p>
          ) : (
            <table className="apps-table mono small" aria-label="Active signal forces">
              <thead>
                <tr>
                  <th>Signal</th>
                  <th>Value</th>
                  <th>@ Time</th>
                  <th />
                </tr>
              </thead>
              <tbody>
                {activeForces.map((f) => (
                  <tr key={f.path} data-testid={`active-force-${f.path}`}>
                    <td>{f.path}</td>
                    <td className="val-one strong">{f.value}</td>
                    <td>{f.applied_at_time == null ? "Unavailable" : `t=${f.applied_at_time}`}</td>
                    <td>
                      <button
                        type="button"
                        className="btn small"
                        data-testid={`release-force-${f.path}`}
                        disabled={!simAvailable}
                        onClick={() => onReleaseSignal(f.path)}
                      >
                        Release
                      </button>
                    </td>
                  </tr>
                ))}
              </tbody>
            </table>
          )}
        </section>
      </div>
    </div>
  );
}
