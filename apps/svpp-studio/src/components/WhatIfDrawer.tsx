// Interactive Counterfactual `what_if` Probe & Live Force / Release / Deposit Drawer.
// - Tab 1 (`whatif`): Snapshot -> temporary 4-state forces -> run +N ticks -> diff -> rollback (zero side effects)
// - Tab 2 (`force`): Live persistent Force, one-shot Deposit, and Release active forces against Studio host

import { useEffect, useState } from "react";
import type {
  ActiveForceEntry,
  SignalSummary,
  WhatIfForceInput,
  WhatIfResponse,
} from "../types";

const LITERAL_PRESETS = ["1'b0", "1'b1", "8'h00", "8'hff", "'x", "4'bzzzz"];

/** Active tab inside {@link WhatIfDrawer} (`"whatif"` counterfactual probe vs. live `"force"`). */
export type WhatIfDrawerTab = "whatif" | "force";

/**
 * Interactive drawer for running zero-side-effect counterfactual `what_if`
 * probes and applying live simulator force/deposit/release overrides.
 */
export function WhatIfDrawer({
  open,
  initialTab = "whatif",
  signals,
  initialSignal,
  defaultStartTime,
  simFinished,
  simAvailable,
  loading,
  result,
  activeForces = [],
  onClose,
  onRun,
  onJumpSignal,
  onForceSignal,
  onDepositSignal,
  onReleaseSignal,
}: {
  open: boolean;
  initialTab?: WhatIfDrawerTab;
  signals: SignalSummary[];
  initialSignal: string | null;
  defaultStartTime: number;
  simFinished: boolean;
  simAvailable: boolean;
  loading: boolean;
  result: WhatIfResponse | null;
  activeForces?: ActiveForceEntry[];
  onClose: () => void;
  onRun: (forces: WhatIfForceInput[], ticks: number, atTime?: number) => void;
  onJumpSignal: (path: string, tStart: number, tEnd: number) => void;
  onForceSignal?: (path: string, value: string) => void;
  onDepositSignal?: (path: string, value: string) => void;
  onReleaseSignal?: (path: string) => void;
}) {
  const fallbackSig =
    initialSignal ??
    signals.find((s) => s.has_x)?.path ??
    signals[0]?.path ??
    "";

  const [tab, setTab] = useState<WhatIfDrawerTab>(initialTab);
  const [forces, setForces] = useState<WhatIfForceInput[]>([
    { path: fallbackSig, value: "8'h00" },
  ]);
  const [ticks, setTicks] = useState("20");
  const [atTimeInput, setAtTimeInput] = useState("");
  const [selectedPath, setLivePath] = useState(fallbackSig);
  const livePath = signals.some(s => s.path === selectedPath) ? selectedPath : "";
  const [liveVal, setLiveVal] = useState("8'h00");

  useEffect(() => {
    if (!open) return;
    setTab(initialTab);
    const target = initialSignal ?? fallbackSig;
    if (target) {
      const sigMeta = signals.find((s) => s.path === target);
      const suggested =
        sigMeta && sigMeta.width === 1
          ? "1'b0"
          : sigMeta
            ? `${sigMeta.width}'h0`
            : "8'h00";
      setLivePath(target);
      setLiveVal(suggested);
      setForces((prev) => {
        if (prev.length === 0) return [{ path: target, value: suggested }];
        return [{ path: target, value: suggested }, ...prev.slice(1)];
      });
    }
  }, [open, initialSignal, initialTab]);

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
            <h2 className="shortcut-title">What-If &amp; Signal Force</h2>
            <p className="shortcut-sub dim small">
              {tab === "whatif"
                ? `Snapshot → temporary 4-state forces → run +${parsedTicks}t → diff → roll back (zero side effects).`
                : "Apply persistent live force, one-shot deposit, or release active overrides on the simulator."}
            </p>
          </div>
          <button type="button" className="btn small" onClick={onClose}>
            Esc
          </button>
        </div>

        <div className="whatif-tabs" role="tablist" aria-label="Force mode tabs">
          <button
            type="button"
            role="tab"
            aria-selected={tab === "whatif"}
            data-testid="whatif-tab-probe"
            className={`btn small ${tab === "whatif" ? "active" : ""}`}
            onClick={() => setTab("whatif")}
          >
            What-If Probe
          </button>
          <button
            type="button"
            role="tab"
            aria-selected={tab === "force"}
            data-testid="whatif-tab-force"
            className={`btn small ${tab === "force" ? "active" : ""}`}
            onClick={() => setTab("force")}
          >
            Force / Release / Deposit ({activeForces.length})
          </button>
        </div>

        {tab === "force" ? (
          <div className="whatif-form" data-testid="whatif-force-tab-body">
            {!simAvailable && <p className="empty small">Open a design in the live simulator to change signal values.</p>}
            <div className="whatif-force-row">
              <select
                className="mono small whatif-sig-select"
                aria-label="Live force signal"
                data-testid="drawer-force-signal"
                value={livePath}
                onChange={(e) => setLivePath(e.target.value)}
              >
                {!livePath && <option value="">{signals.length ? "Choose a signal" : "No signals"}</option>}
                {signals.map((sig) => (
                  <option key={sig.path} value={sig.path}>
                    {sig.path} ({sig.width}b · {sig.value_at_c1})
                  </option>
                ))}
              </select>
              <input
                className="tool-input mono small whatif-val-input"
                aria-label="Live force literal"
                data-testid="drawer-force-value"
                placeholder="e.g. 8'h00, 1'b1"
                value={liveVal}
                onChange={(e) => setLiveVal(e.target.value)}
              />
            </div>

            <div className="whatif-presets small">
              <span className="muted">Presets:</span>
              {LITERAL_PRESETS.map((lit) => (
                <button
                  key={lit}
                  type="button"
                  className="mini-btn mono"
                  onClick={() => setLiveVal(lit)}
                >
                  {lit}
                </button>
              ))}
            </div>

            <div className="whatif-window-row small">
              <button
                type="button"
                className="btn welcome-primary-btn"
                data-testid="drawer-apply-force"
                disabled={!simAvailable || !livePath || !liveVal.trim()}
                onClick={() => onForceSignal?.(livePath, liveVal.trim())}
              >
                Apply Force
              </button>
              <button
                type="button"
                className="btn"
                data-testid="drawer-apply-deposit"
                disabled={!simAvailable || !livePath || !liveVal.trim()}
                onClick={() => onDepositSignal?.(livePath, liveVal.trim())}
              >
                Deposit (One-Shot)
              </button>
              <button
                type="button"
                className="btn"
                data-testid="drawer-apply-release"
                disabled={!simAvailable || !livePath}
                onClick={() => onReleaseSignal?.(livePath)}
              >
                Release Signal
              </button>
            </div>

            <div className="whatif-results" style={{ padding: "8px 0 0" }}>
              <div className="strong small" style={{ marginBottom: 6 }}>
                Active Persistent Forces ({activeForces.length})
              </div>
              {activeForces.length === 0 ? (
                <p className="empty small">No active signal forces in session.</p>
              ) : (
                <table className="apps-table mono small" aria-label="Active forces table">
                  <thead>
                    <tr>
                      <th>Signal</th>
                      <th>Value</th>
                      <th>@ t</th>
                      <th />
                    </tr>
                  </thead>
                  <tbody>
                    {activeForces.map((af) => (
                      <tr key={af.path} data-testid={`drawer-active-force-${af.path}`}>
                        <td>{af.path}</td>
                        <td className="val-one strong">{af.value}</td>
                        <td>{af.applied_at_time ?? "Unavailable"}</td>
                        <td>
                          <button
                            type="button"
                            className="mini-btn"
                            disabled={!simAvailable}
                            onClick={() => onReleaseSignal?.(af.path)}
                          >
                            Release
                          </button>
                        </td>
                      </tr>
                    ))}
                  </tbody>
                </table>
              )}
            </div>
          </div>
        ) : (
          <>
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
          </>
        )}
      </aside>
    </div>
  );
}
