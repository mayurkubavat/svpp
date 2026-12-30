// Dedicated SVA Assertions & Cover Monitor Panel:
// - Displays PASS / FAIL / VACUOUS / COVERED assertion & cover property status
// - Hit/fail counts + click-to-jump C1 to first failure/hit timestamp & source location

import { useMemo, useState } from "react";
import { SILICON_VERDICTS, type VerdictKind } from "@silicon/workbench-kit";
import { useListKeyboardNav } from "../hooks/useListKeyboardNav";
import { RefreshIcon } from "./Icons";
import type { AssertionsReportPayload, AssertionStatusKind, AssertionSummary } from "../types";

function verdictForStatus(status: AssertionStatusKind): VerdictKind {
  switch (status) {
    case "PASS":
      return "proven";
    case "FAIL":
      return "cex";
    case "COVERED":
      return "covered";
    case "VACUOUS":
      return "undet";
    case "UNEVALUATED":
    case "DISABLED":
    default:
      return "unreach";
  }
}

// Older hosts initialized unexecuted declarations to PASS.
function checkStatus(item: AssertionSummary): AssertionStatusKind {
  return item.status === "PASS" && !item.pass_count ? "UNEVALUATED" : item.status;
}

function badgeClass(status: AssertionStatusKind): string {
  switch (status) {
    case "FAIL":
      return "pill-fail";
    case "PASS":
      return "pill-pass";
    case "COVERED":
      return "pill-info";
    case "UNEVALUATED":
    case "DISABLED":
      return "muted";
    case "VACUOUS":
    default:
      return "pill-warn";
  }
}

/**
 * SVA Assertions & Cover monitor panel (`svAssert`) displaying assertion
 * statuses, hit/fail counts, filtering, and click-to-jump waveform/source links.
 */
export function AssertionsPanel({
  report,
  onRefresh,
  onInspect,
  onJumpTime,
  onJumpSource,
}: {
  report: AssertionsReportPayload | null;
  onRefresh: () => void;
  onInspect?: (selected?: AssertionSummary) => void;
  onJumpTime: (time: number, label: string) => void;
  onJumpSource?: (file: string, line: number) => void;
}) {
  const [filter, setFilter] = useState<"ALL" | AssertionStatusKind>("ALL");

  const items = useMemo(() => {
    if (!report) return [];
    if (filter === "ALL") return report.items;
    return report.items.filter((a) => checkStatus(a) === filter);
  }, [report, filter]);

  const unevaluated = report?.unevaluated ??
    report?.items.filter((a) => checkStatus(a) === "UNEVALUATED").length ?? 0;

  const jumpLoc = (loc?: string | null) => {
    if (!loc || !onJumpSource) return;
    const idx = loc.lastIndexOf(":");
    if (idx <= 0) return;
    const f = loc.slice(0, idx);
    const ln = Number(loc.slice(idx + 1));
    if (Number.isSafeInteger(ln) && ln > 0) onJumpSource(f, ln);
  };

  const { activeIdx, setActiveIdx, onKeyDown } = useListKeyboardNav({
    items,
    onActivate: (a) => {
      if (a.fail_count > 0 && onInspect) {
        onInspect(a);
        return;
      }
      const targetTime = a.fail_count > 0 ? a.first_fail_time : a.first_hit_time;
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
      onKeyDown={(event) => {
        if (event.target === event.currentTarget) onKeyDown(event);
      }}
    >
      <div className="pane-bar">
        <span className="strong small">SVA Assertions</span>
        {report && (
          <div className="panel-pills mono small">
            {report.passed > 0 && <span className="status-pill pill-pass">PASS {report.passed}</span>}
            {unevaluated > 0 && (
              <span className="status-pill muted" title="Checks with no recorded evaluation">
                Unevaluated {unevaluated}
              </span>
            )}
            <span className="status-pill pill-fail">FAIL {report.failed}</span>
            <span className="status-pill pill-warn">VAC {report.vacuous}</span>
            <span className="status-pill pill-info">COV {report.covered}</span>
          </div>
        )}
        {report && report.failed > 0 && onInspect && (
          <button
            type="button"
            className="inspect-failure small"
            title="Move C1 to the first failure and open its source line"
            onClick={() => onInspect()}
          >
            Inspect first failure
          </button>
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
          <option value="UNEVALUATED">UNEVALUATED</option>
          <option value="DISABLED">DISABLED</option>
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
          <p className="empty small">
            {!report ? "Assertion report unavailable." : report.items.length === 0
              ? "No assertions recorded for this run." : "No assertions match the selected filter."}
          </p>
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
                const status = checkStatus(a);
                const verdict = SILICON_VERDICTS[verdictForStatus(status)];
                const targetTime = a.fail_count > 0 ? a.first_fail_time : a.first_hit_time;
                return (
                  <tr
                    key={a.id}
                    data-testid={`assertion-row-${a.label}`}
                    data-kbd-active={idx === activeIdx ? "true" : undefined}
                    className={idx === activeIdx ? "kbd-row-active" : undefined}
                    onClick={() => setActiveIdx(idx)}
                  >
                    <td>
                      <span className={`status-pill mono ${badgeClass(status)}`}>
                        <span aria-hidden="true" style={{ marginRight: 3 }}>{verdict.glyph}</span>
                        {status}
                      </span>
                    </td>
                    <td>
                      {a.fail_count > 0 && onInspect ? (
                        <button
                          type="button"
                          className="link mono strong"
                          title="Inspect this failure in svWave and svSource"
                          aria-label={`Inspect failure for ${a.label}${a.loc ? ` at ${a.loc}` : ""}`}
                          onClick={() => onInspect(a)}
                        >
                          {a.label}
                        </button>
                      ) : <div className="mono strong">{a.label}</div>}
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
