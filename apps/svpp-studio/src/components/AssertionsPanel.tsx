// Dedicated SVA Assertions & Cover Monitor Panel:
// - Displays PASS / FAIL / VACUOUS / COVERED assertion & cover property status
// - Hit/fail counts + click-to-jump C1 to first failure/hit timestamp & source location

import { useMemo, useState } from "react";
import { useListKeyboardNav } from "../hooks/useListKeyboardNav";
import { RefreshIcon } from "./Icons";
import type { AssertionsReportPayload, AssertionStatusKind } from "../types";

function badgeClass(status: AssertionStatusKind): string {
  switch (status) {
    case "FAIL":
      return "pill-fail";
    case "PASS":
      return "pill-pass";
    case "COVERED":
      return "pill-info";
    case "VACUOUS":
    default:
      return "pill-warn";
  }
}

export function AssertionsPanel({
  report,
  onRefresh,
  onJumpTime,
  onJumpSource,
}: {
  report: AssertionsReportPayload | null;
  onRefresh: () => void;
  onJumpTime: (time: number, label: string) => void;
  onJumpSource?: (file: string, line: number) => void;
}) {
  const [filter, setFilter] = useState<"ALL" | AssertionStatusKind>("ALL");

  const items = useMemo(() => {
    if (!report) return [];
    if (filter === "ALL") return report.items;
    return report.items.filter((a) => a.status === filter);
  }, [report, filter]);

  const jumpLoc = (loc?: string | null) => {
    if (!loc || !onJumpSource) return;
    const idx = loc.lastIndexOf(":");
    if (idx <= 0) return;
    const f = loc.slice(0, idx);
    const ln = Number(loc.slice(idx + 1));
    if (Number.isFinite(ln) && ln > 0) onJumpSource(f, ln);
  };

  const { activeIdx, setActiveIdx, onKeyDown } = useListKeyboardNav({
    items,
    onActivate: (a) => {
      const targetTime = a.first_fail_time ?? a.first_hit_time;
      if (targetTime !== null) {
        onJumpTime(targetTime, a.label);
      } else {
        jumpLoc(a.loc);
      }
    },
  });

  return (
    <div
      className="pane-column feature-panel"
      data-testid="assertions-panel"
      tabIndex={0}
      onKeyDown={onKeyDown}
    >
      <div className="pane-bar">
        <span className="strong small">SVA Assertions</span>
        {report && (
          <div className="panel-pills mono small">
            <span className="status-pill pill-pass">PASS {report.passed}</span>
            <span className="status-pill pill-fail">FAIL {report.failed}</span>
            <span className="status-pill pill-warn">VAC {report.vacuous}</span>
            <span className="status-pill pill-info">COV {report.covered}</span>
          </div>
        )}
        <span className="spacer" />
        <select
          className="small"
          aria-label="Filter assertions by status"
          data-testid="assertions-status-filter"
          value={filter}
          onChange={(e) => setFilter(e.target.value as "ALL" | AssertionStatusKind)}
        >
          <option value="ALL">All</option>
          <option value="FAIL">FAIL</option>
          <option value="PASS">PASS</option>
          <option value="VACUOUS">VACUOUS</option>
          <option value="COVERED">COVERED</option>
        </select>
        <button
          type="button"
          className="ico-btn-bare"
          aria-label="Refresh assertions"
          title="Refresh SVA assertion summary"
          onClick={onRefresh}
        >
          <RefreshIcon size={13} />
        </button>
      </div>

      <div className="pane-body feature-panel-body">
        {items.length === 0 ? (
          <p className="empty small">No SVA assertions matching current filter.</p>
        ) : (
          <table className="apps-table small" aria-label="SVA assertions">
            <thead>
              <tr>
                <th>Status</th>
                <th>Property</th>
                <th>Kind</th>
                <th>Pass / Fail / Cov</th>
                <th>First Event</th>
                <th>Source</th>
              </tr>
            </thead>
            <tbody>
              {items.map((a, idx) => {
                const targetTime = a.first_fail_time ?? a.first_hit_time;
                return (
                  <tr
                    key={a.id}
                    data-testid={`assertion-row-${a.label}`}
                    data-kbd-active={idx === activeIdx ? "true" : undefined}
                    className={idx === activeIdx ? "kbd-row-active" : undefined}
                    onClick={() => setActiveIdx(idx)}
                  >
                    <td>
                      <span className={`status-pill mono ${badgeClass(a.status)}`}>{a.status}</span>
                    </td>
                    <td>
                      <div className="mono strong">{a.label}</div>
                      {a.message && <div className="muted small">{a.message}</div>}
                    </td>
                    <td className="mono muted">{a.kind}</td>
                    <td className="mono">
                      {a.pass_count} / <span className={a.fail_count > 0 ? "val-x strong" : ""}>{a.fail_count}</span> / {a.cover_count}
                    </td>
                    <td>
                      {targetTime !== null ? (
                        <button
                          type="button"
                          className="btn small mono"
                          data-testid={`assertion-jump-${a.label}`}
                          title={`Jump C1 to t=${targetTime}`}
                          onClick={() => onJumpTime(targetTime, a.label)}
                        >
                          @ t={targetTime}
                        </button>
                      ) : (
                        <span className="muted mono">—</span>
                      )}
                    </td>
                    <td className="mono">
                      {a.loc ? (
                        <button
                          type="button"
                          className="link mono small"
                          onClick={() => jumpLoc(a.loc)}
                        >
                          {a.loc}
                        </button>
                      ) : (
                        "—"
                      )}
                    </td>
                  </tr>
                );
              })}
            </tbody>
          </table>
        )}
      </div>
    </div>
  );
}
