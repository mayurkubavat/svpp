// Dedicated Multi-Error Diagnostics Panel (`DiagnosticBag` E1xxx..E9xxx / W1xxx..W3xxx):
// - Severity filter (All / Errors / Warnings)
// - Code snippet + caret highlight
// - Click-to-jump `file:line` directly into `SourceView`

import { useMemo, useState } from "react";
import { useListKeyboardNav } from "../hooks/useListKeyboardNav";
import { RefreshIcon } from "./Icons";
import type { DiagnosticsReportPayload } from "../types";

/**
 * Compiler & elaboration diagnostics panel (`svDiag`) with severity filtering,
 * source code caret snippets, and click-to-jump navigation to `svSource`.
 */
export function DiagnosticsPanel({
  report,
  onRefresh,
  onJumpSource,
}: {
  report: DiagnosticsReportPayload | null;
  onRefresh: () => void;
  onJumpSource: (file: string, line: number) => void;
}) {
  const [severityFilter, setSeverityFilter] = useState<"all" | "error" | "warning">("all");

  const items = useMemo(() => {
    if (!report) return [];
    if (severityFilter === "all") return report.items;
    return report.items.filter((d) => d.severity === severityFilter);
  }, [report, severityFilter]);

  const { activeIdx, setActiveIdx, onKeyDown } = useListKeyboardNav({
    items,
    onActivate: (d) => onJumpSource(d.file, d.line),
  });

  return (
    <div
      className="pane-column feature-panel"
      data-testid="diagnostics-panel"
      tabIndex={0}
      onKeyDown={onKeyDown}
    >
      <div className="pane-bar">
        <span className="strong small">Diagnostics</span>
        {report && (
          <div className="panel-pills mono small">
            <span className="status-pill pill-fail" data-testid="diag-error-count">
              {report.error_count} errors
            </span>
            <span className="status-pill pill-warn" data-testid="diag-warning-count">
              {report.warning_count} warnings
            </span>
          </div>
        )}
        <span className="spacer" />
        <select
          className="small"
          aria-label="Filter diagnostics by severity"
          data-testid="diagnostics-severity-filter"
          value={severityFilter}
          onChange={(e) => setSeverityFilter(e.target.value as "all" | "error" | "warning")}
        >
          <option value="all">All</option>
          <option value="error">Errors</option>
          <option value="warning">Warnings</option>
        </select>
        <button
          type="button"
          className="ico-btn-bare"
          aria-label="Refresh diagnostics"
          title="Refresh compiler diagnostics"
          onClick={onRefresh}
        >
          <RefreshIcon size={13} />
        </button>
      </div>

      <div className="pane-body feature-panel-body">
        {items.length === 0 ? (
          <p className="empty small">Zero compiler diagnostics in current filter.</p>
        ) : (
          <div className="diag-list">
            {items.map((d, idx) => {
              const pad = Math.max(0, (d.col || 1) - 1);
              const caret = "^".repeat(Math.max(1, d.caret_len ?? 1));
              return (
                <button
                  key={d.id}
                  type="button"
                  className={`diag-card diag-${d.severity} ${idx === activeIdx ? "kbd-row-active" : ""}`}
                  data-testid={`diag-item-${d.code}`}
                  data-kbd-active={idx === activeIdx ? "true" : undefined}
                  onClick={() => {
                    setActiveIdx(idx);
                    onJumpSource(d.file, d.line);
                  }}
                >
                  <div className="diag-head small">
                    <span
                      className={`status-pill mono ${
                        d.severity === "error"
                          ? "pill-fail"
                          : d.severity === "warning"
                            ? "pill-warn"
                            : "pill-info"
                      }`}
                    >
                      {d.code}
                    </span>
                    <span className="strong">{d.message}</span>
                    <span className="spacer" />
                    <span className="mono muted">
                      {d.file}:{d.line}:{d.col}
                    </span>
                  </div>
                  {d.snippet && (
                    <pre className="diag-snippet mono">
                      {`${d.snippet}\n${" ".repeat(pad)}${caret}`}
                    </pre>
                  )}
                </button>
              );
            })}
          </div>
        )}
      </div>
    </div>
  );
}
