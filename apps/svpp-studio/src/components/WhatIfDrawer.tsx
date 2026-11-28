// Interactive zero-side-effect `Simulator::what_if` Counterfactual Force Drawer.
// Pick one or more signals + 4-state SystemVerilog literals (`1'b0`, `1'b1`, `8'h00`, `'x`),
// run a snapshot/rollback counterfactual probe for `+N` ticks, inspect `changed_signals`
// before -> after diffs + `stdout_delta`, and jump directly to affected signals in `TraceView`.

import { useEffect, useState } from "react";
import type { SignalSummary, WhatIfForceInput, WhatIfResponse } from "../types";

const LITERAL_PRESETS = ["1'b0", "1'b1", "8'h00", "8'hff", "'x", "4'bzzzz"];

export function WhatIfDrawer({
  open,
  signals,
  initialSignal,
  defaultStartTime,
  simFinished,
  simAvailable,
  loading,
  result,
  onClose,
  onRun,
  onJumpSignal,
}: {
  open: boolean;
  signals: SignalSummary[];
  initialSignal: string | null;
  defaultStartTime: number;
  simFinished: boolean;
  simAvailable: boolean;
  loading: boolean;
  result: WhatIfResponse | null;
  onClose: () => void;
  onRun: (forces: WhatIfForceInput[], ticks: number, atTime?: number) => void;
  onJumpSignal: (path: string, tStart: number, tEnd: number) => void;
}) {
  const fallbackSig =
    initialSignal ??
    signals.find((s) => s.has_x)?.path ??
    signals[0]?.path ??
    "";

  const [forces, setForces] = useState<WhatIfForceInput[]>([
    { path: fallbackSig, value: "8'h00" },
  ]);
  const [ticks, setTicks] = useState("20");
  const [atTimeInput, setAtTimeInput] = useState("");

  useEffect(() => {
    if (!open) return;
    const target = initialSignal ?? fallbackSig;
    if (target) {
      setForces((prev) => {
        if (prev.length === 0) return [{ path: target, value: "8'h00" }];
        const sigMeta = signals.find((s) => s.path === target);
        const suggested =
          sigMeta && sigMeta.width === 1
            ? "1'b0"
            : sigMeta
              ? `${sigMeta.width}'h0`
              : "8'h00";
        return [{ path: target, value: suggested }, ...prev.slice(1)];
      });
    }
  }, [open, initialSignal]);

  useEffect(() => {
    if (!open) return;
    const onKey = (e: KeyboardEvent) => {
      if (e.key === "Escape") {
        e.preventDefault();
        onClose();
      }
    };
    window.addEventListener("keydown", onKey);
    return () => window.removeEventListener("keydown", onKey);
  }, [open, onClose]);

  if (!open) return null;

  const parsedTicks = Math.max(1, Number.parseInt(ticks, 10) || 20);
  const parsedAtTime =
    atTimeInput.trim() === "" ? undefined : Math.max(0, Number.parseInt(atTimeInput, 10) || 0);
  const validForces = forces.filter((f) => f.path.trim() && f.value.trim());

  return (
    <div
      className="whatif-backdrop"
      onMouseDown={(e) => {
        if (e.target === e.currentTarget) onClose();
      }}
    >
      <aside
        className="whatif-drawer"
        role="dialog"
        aria-modal="true"
        aria-label="What-If Counterfactual Force Probe"
        data-testid="whatif-drawer"
      >
        <div className="shortcut-head">
          <div>
            <h2 className="shortcut-title">What-If Counterfactual Force Probe</h2>
            <p className="shortcut-sub dim small">
              Snapshot → apply temporary 4-state forces → run +{parsedTicks}t → diff → roll back cleanly (zero side effects).
            </p>
          </div>
          <button type="button" className="btn small" onClick={onClose}>
            Esc
          </button>
        </div>

        <form
          className="whatif-form"
          onSubmit={(e) => {
            e.preventDefault();
            if (validForces.length === 0 || !simAvailable || loading) return;
            onRun(validForces, parsedTicks, parsedAtTime);
          }}
        >
          <div className="whatif-section-head small">
            <span className="strong">Temporary Forces (4-state SV literals)</span>
            <button
              type="button"
              className="btn small"
              onClick={() =>
                setForces((prev) => [
                  ...prev,
                  { path: signals[0]?.path ?? "", value: "1'b0" },
                ])
              }
            >
              + Add Force
            </button>
          </div>

          <div className="whatif-forces-list">
            {forces.map((f, idx) => (
              <div key={idx} className="whatif-force-row">
                <select
                  className="mono small whatif-sig-select"
                  aria-label={`Force signal ${idx + 1}`}
                  value={f.path}
                  onChange={(e) => {
                    const nextPath = e.target.value;
                    setForces((prev) =>
                      prev.map((item, i) => (i === idx ? { ...item, path: nextPath } : item)),
                    );
                  }}
                >
                  {signals.length === 0 && <option value="">No signals</option>}
                  {signals.map((sig) => (
                    <option key={sig.path} value={sig.path}>
                      {sig.path} ({sig.width}b · {sig.value_at_c1})
                    </option>
                  ))}
                </select>
                <input
                  className="tool-input mono small whatif-val-input"
                  aria-label={`Force literal ${idx + 1}`}
                  placeholder="e.g. 8'h00, 1'b1, 'x"
                  value={f.value}
                  onChange={(e) => {
                    const nextVal = e.target.value;
                    setForces((prev) =>
                      prev.map((item, i) => (i === idx ? { ...item, value: nextVal } : item)),
                    );
                  }}
                />
                {forces.length > 1 && (
                  <button
                    type="button"
                    className="btn small"
                    aria-label={`Remove force ${idx + 1}`}
                    onClick={() => setForces((prev) => prev.filter((_, i) => i !== idx))}
                  >
                    ×
                  </button>
                )}
              </div>
            ))}
          </div>

          <div className="whatif-presets small">
            <span className="muted">Presets:</span>
            {LITERAL_PRESETS.map((lit) => (
              <button
                key={lit}
                type="button"
                className="mini-btn mono"
                onClick={() =>
                  setForces((prev) =>
                    prev.length > 0
                      ? [{ ...prev[0], value: lit }, ...prev.slice(1)]
                      : [{ path: fallbackSig, value: lit }],
                  )
                }
              >
                {lit}
              </button>
            ))}
          </div>

          <div className="whatif-window-row small">
            <label className="field">
              <span className="muted">Window (+ticks)</span>
              <input
                type="number"
                min={1}
                max={100000}
                className="tool-input mono small"
                style={{ minWidth: 82, width: 88 }}
                aria-label="What-if tick window"
                value={ticks}
                onChange={(e) => setTicks(e.target.value)}
              />
            </label>
            <label className="field">
              <span className="muted">Start @ t</span>
              <input
                type="number"
                min={0}
                className="tool-input mono small"
                style={{ minWidth: 96, width: 108 }}
                aria-label="What-if start time"
                placeholder={simFinished ? `C1 (${defaultStartTime})` : `Live (${defaultStartTime})`}
                value={atTimeInput}
                onChange={(e) => setAtTimeInput(e.target.value)}
              />
            </label>
            <span className="spacer" />
            <button
              type="submit"
              className="btn welcome-primary-btn"
              disabled={!simAvailable || validForces.length === 0 || loading}
            >
              {loading ? "Probing…" : "Run What-If Probe"}
            </button>
          </div>

          {!simAvailable && (
            <p className="empty small" style={{ padding: "4px 0" }}>
              Static VCD/FST trace loaded — load a `.sv` design or built-in demo to run counterfactual probes.
            </p>
          )}
        </form>

        <div className="whatif-results pane-body">
          {result ? (
            <>
              <div className="whatif-meta small mono">
                <span className="status-pill pill-resolved">rolled_back</span>
                <span className="status-pill pill-warn">under_ai</span>
                <span>
                  t={result.start_time} → {result.end_time} ({result.stop_reason})
                </span>
                <span className="spacer" />
                <strong>{result.changed_signals.length} changed</strong>
              </div>

              {result.changed_signals.length === 0 ? (
                <p className="empty small">
                  No signal values diverged within +{result.ticks}t under the forced stimulus.
                </p>
              ) : (
                <table className="apps-table mono" aria-label="What-if signal differences">
                  <thead>
                    <tr>
                      <th>Signal</th>
                      <th>Before</th>
                      <th>After</th>
                      <th />
                    </tr>
                  </thead>
                  <tbody>
                    {result.changed_signals.map((diff) => (
                      <tr key={diff.path}>
                        <td className="ellipsis" title={diff.path}>
                          {diff.path}
                        </td>
                        <td className={diff.before_has_x ? "val-x" : "muted"}>{diff.before}</td>
                        <td className={diff.after_has_x ? "val-x" : "val-one"}>{diff.after}</td>
                        <td>
                          <button
                            type="button"
                            className="mini-btn"
                            title={`Jump to ${diff.path} in TraceView`}
                            onClick={() => {
                              onJumpSignal(diff.path, result.start_time, result.end_time);
                              onClose();
                            }}
                          >
                            Jump
                          </button>
                        </td>
                      </tr>
                    ))}
                  </tbody>
                </table>
              )}

              {result.stdout_delta.trim() && (
                <div className="console-stdout small mono" style={{ marginTop: 10 }}>
                  <div className="muted">Counterfactual stdout_delta:</div>
                  <pre>{result.stdout_delta}</pre>
                </div>
              )}
            </>
          ) : (
            <p className="empty small">
              Pick a signal (e.g. <code>x_origin_pipe.stage1_q</code> = <code>8&apos;h00</code>) and click{" "}
              <strong>Run What-If Probe</strong> to preview downstream changes without mutating your live trace.
            </p>
          )}
        </div>
      </aside>
    </div>
  );
}
