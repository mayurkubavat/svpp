// =============================================================================
// apps/svpp-studio/src/components/UvmPanel.tsx
// Dedicated UVM Topology, Objection Timeline & RAL Register Inspector Panel
// =============================================================================

import { useMemo, useState } from "react";
import { useListKeyboardNav } from "../hooks/useListKeyboardNav";
import { RefreshIcon } from "./Icons";
import type { UvmReportPayload } from "../types";

type UvmSubTab = "topology" | "objections" | "ral";

/**
 * UVM 1.2 & RAL inspector panel (`svUVM`) showing component topology,
 * objection timeline events, and RAL register mirror/hardware state.
 */
export function UvmPanel({
  report,
  onRefresh,
  onJumpSignalTime,
  onAddSignalsToWave,
}: {
  report: UvmReportPayload | null;
  onRefresh: () => void;
  onJumpSignalTime?: (signal: string | null, time: number) => void;
  onAddSignalsToWave?: (paths: string[]) => void;
}) {
  const [tab, setTab] = useState<UvmSubTab>("ral");

  const available = report?.available ?? report?.has_uvm_classes;
  const driftCount = report?.ral_registers.filter((r) => r.mismatch).length ?? 0;

  const activeList = useMemo(() => {
    if (!available || !report) return [];
    if (tab === "ral") return report.ral_registers;
    if (tab === "objections") return report.objections;
    return report.components;
  }, [available, report, tab]);

  const { activeIdx, setActiveIdx, onKeyDown } = useListKeyboardNav<unknown>({
    items: activeList,
    onActivate: (_item, idx) => {
      if (!report) return;
      if (tab === "ral") {
        const reg = report.ral_registers[idx];
        if (reg) {
          onAddSignalsToWave?.([reg.signal_path]);
          onJumpSignalTime?.(reg.signal_path, reg.last_access_time);
        }
      } else if (tab === "objections") {
        const ob = report.objections[idx];
        if (ob) onJumpSignalTime?.(null, ob.time);
      }
    },
  });

  return (
    <div
      className="pane-column feature-panel"
      data-testid="uvm-panel"
      tabIndex={0}
      onKeyDown={(e) => { if (e.target === e.currentTarget) onKeyDown(e); }}
    >
      <div className="pane-bar">
        <span className="strong small">UVM &amp; RAL Inspector</span>
        {available && report && (
          <span className="status-pill mono small" data-testid="uvm-summary-pill">
            {report.components.length} comps · {report.ral_registers.length} regs
            {driftCount > 0 ? ` · ${driftCount} drift` : ""}
          </span>
        )}
        <span className="spacer" />
        {available && <div className="seg-group" role="tablist" aria-label="UVM views">
          <button
            type="button"
            role="tab"
            aria-selected={tab === "topology"}
            className={`btn small ${tab === "topology" ? "ico-active" : ""}`}
            data-testid="uvm-tab-topology"
            onClick={() => setTab("topology")}
          >
            Topology
          </button>
          <button
            type="button"
            role="tab"
            aria-selected={tab === "objections"}
            className={`btn small ${tab === "objections" ? "ico-active" : ""}`}
            data-testid="uvm-tab-objections"
            onClick={() => setTab("objections")}
          >
            Objections
          </button>
          <button
            type="button"
            role="tab"
            aria-selected={tab === "ral"}
            className={`btn small ${tab === "ral" ? "ico-active" : ""}`}
            data-testid="uvm-tab-ral"
            onClick={() => setTab("ral")}
          >
            RAL
          </button>
        </div>}
        <button
          type="button"
          className="ico-btn-bare"
          aria-label="Refresh UVM report"
          title="Refresh UVM & RAL telemetry"
          onClick={onRefresh}
        >
          <RefreshIcon size={13} />
        </button>
      </div>

      <div className="pane-body feature-panel-body">
        {!report ? (
          <p className="empty small">No UVM report loaded.</p>
        ) : !available ? (
          <div className="evidence-note small" role="status">
            <strong>UVM data unavailable</strong>
            <span>This run contains no UVM recording. Use svTree to inspect RTL signals and hierarchy.</span>
          </div>
        ) : tab === "topology" ? (
          <section className="panel-section" aria-label="UVM Topology and TLM connectivity">
            <div className="panel-section-title small strong">
              Component Hierarchy &amp; TLM Connectivity
            </div>
            {report.components.length === 0 ? (
              <p className="empty small">No scopes or UVM components elaborated.</p>
            ) : (
              <div className="cov-grid">
                {report.components.map((comp) => (
                  <div
                    key={comp.path}
                    className="cov-card"
                    data-testid={`uvm-comp-${comp.name}`}
                  >
                    <div className="cov-card-head small">
                      <span className="mono strong">{comp.path}</span>
                      <span className="status-pill mono small">{comp.role}</span>
                    </div>
                    <div className="small muted mono">
                      {comp.signal_count} signals · {comp.connected ? "TLM connected" : "unconnected"}
                    </div>
                    {comp.ports.length > 0 && (
                      <div className="cov-bins-list" style={{ marginTop: 4 }}>
                        {comp.ports.slice(0, 6).map((p) => (
                          <span key={p} className="cov-bin-chip mono small bin-hit">
                            {p}
                          </span>
                        ))}
                      </div>
                    )}
                  </div>
                ))}
              </div>
            )}
          </section>
        ) : tab === "objections" ? (
          <section className="panel-section" aria-label="UVM Objection Timeline">
            <div className="panel-section-title small strong">
              Objection &amp; Phase Timeline
            </div>
            {report.objections.length === 0 ? (
              <p className="empty small">No objection events recorded.</p>
            ) : (
              <div className="cov-group-card">
                {report.objections.map((ob, idx) => (
                  <div
                    key={`${ob.component}-${ob.time}-${idx}`}
                    className={`cov-cp-head small mono ${idx === activeIdx ? "kbd-row-active" : ""}`}
                    data-testid={`uvm-objection-${idx}`}
                    data-kbd-active={idx === activeIdx ? "true" : undefined}
                    style={{ padding: "4px 0" }}
                    onClick={() => setActiveIdx(idx)}
                  >
                    <span>
                      [{ob.phase}] {ob.component} —{" "}
                      <strong style={{ color: ob.action === "raise" ? "#f59e0b" : "#10b981" }}>
                        {ob.action.toUpperCase()}
                      </strong>{" "}
                      (count={ob.count})
                    </span>
                    <button
                      type="button"
                      className="btn small mono"
                      onClick={() => onJumpSignalTime?.(null, ob.time)}
                    >
                      @{ob.time}
                    </button>
                  </div>
                ))}
              </div>
            )}
          </section>
        ) : (
          <section className="panel-section" aria-label="UVM RAL Register Inspector">
            <div className="panel-section-title small strong">
              RAL Register Map (Desired vs. Mirrored vs. Hardware @ t={report.query_time})
            </div>
            {report.ral_registers.length === 0 ? (
              <p className="empty small">No register model was recorded for this run.</p>
            ) : (
              <div className="cov-group-card">
                <table className="ral-table mono small" style={{ width: "100%", borderCollapse: "collapse" }}>
                  <thead>
                    <tr style={{ textAlign: "left", borderBottom: "1px solid var(--border)" }}>
                      <th style={{ padding: "4px 6px" }}>Offset</th>
                      <th style={{ padding: "4px 6px" }}>Register</th>
                      <th style={{ padding: "4px 6px" }}>Acc</th>
                      <th style={{ padding: "4px 6px" }}>Mirrored</th>
                      <th style={{ padding: "4px 6px" }}>Hardware</th>
                      <th style={{ padding: "4px 6px" }}>Status</th>
                      <th style={{ padding: "4px 6px" }} />
                    </tr>
                  </thead>
                  <tbody>
                    {report.ral_registers.map((r, idx) => (
                      <tr
                        key={r.signal_path}
                        data-testid={`uvm-ral-${r.name}`}
                        data-kbd-active={idx === activeIdx ? "true" : undefined}
                        className={idx === activeIdx ? "kbd-row-active" : undefined}
                        onClick={() => setActiveIdx(idx)}
                        style={{
                          borderBottom: "1px solid var(--border-subtle, var(--border))",
                          background: r.mismatch ? "rgba(239, 68, 68, 0.08)" : undefined,
                        }}
                      >
                        <td style={{ padding: "4px 6px" }}>{r.offset}</td>
                        <td style={{ padding: "4px 6px" }} title={r.signal_path}>
                          {r.block}.{r.name}
                        </td>
                        <td style={{ padding: "4px 6px" }}>{r.access}</td>
                        <td style={{ padding: "4px 6px" }}>{r.mirrored}</td>
                        <td
                          style={{
                            padding: "4px 6px",
                            color: r.mismatch ? "#ef4444" : undefined,
                            fontWeight: r.mismatch ? 600 : undefined,
                          }}
                        >
                          {r.hardware}
                        </td>
                        <td style={{ padding: "4px 6px" }}>
                          <span
                            className={`cov-bin-chip mono small ${r.mismatch ? "bin-illegal" : "bin-hit"}`}
                          >
                            {r.mismatch ? "DRIFT" : "SYNC"}
                          </span>
                        </td>
                        <td style={{ padding: "4px 6px", textAlign: "right" }}>
                          <button
                            type="button"
                            className="btn small mono"
                            data-testid={`uvm-ral-wave-${r.name}`}
                            onClick={() => {
                              onAddSignalsToWave?.([r.signal_path]);
                              onJumpSignalTime?.(r.signal_path, r.last_access_time);
                            }}
                          >
                            Wave @{r.last_access_time}
                          </button>
                        </td>
                      </tr>
                    ))}
                  </tbody>
                </table>
              </div>
            )}
          </section>
        )}
      </div>
    </div>
  );
}
