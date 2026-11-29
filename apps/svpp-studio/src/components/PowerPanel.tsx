// Dedicated UPF 3.1 Power Intent Panel:
// - Power domains, power states (`ON`, `OFF`, `RETENTION`, `SLEEP`), supply nets,
//   isolation & retention strategies, and corrupted signal counts
// - Static/runtime power-lint findings table with clickable source navigation

import { useListKeyboardNav } from "../hooks/useListKeyboardNav";
import { RefreshIcon } from "./Icons";
import type { PowerReportPayload } from "../types";

function stateBadgeClass(state: string): string {
  const up = state.toUpperCase();
  if (up === "ON" || up === "NORMAL") return "pill-pass";
  if (up === "OFF" || up === "CORRUPT") return "pill-fail";
  return "pill-warn";
}

export function PowerPanel({
  report,
  onRefresh,
  onJumpSource,
}: {
  report: PowerReportPayload | null;
  onRefresh: () => void;
  onJumpSource?: (file: string, line: number) => void;
}) {
  const jumpLoc = (loc?: string | null) => {
    if (!loc || !onJumpSource) return;
    const idx = loc.lastIndexOf(":");
    if (idx <= 0) return;
    const f = loc.slice(0, idx);
    const ln = Number(loc.slice(idx + 1));
    if (Number.isFinite(ln) && ln > 0) onJumpSource(f, ln);
  };

  const lintItems = report?.lint_findings ?? [];
  const { activeIdx, setActiveIdx, onKeyDown } = useListKeyboardNav({
    items: lintItems,
    onActivate: (f) => jumpLoc(f.loc),
  });

  return (
    <div
      className="pane-column feature-panel"
      data-testid="power-panel"
      tabIndex={0}
      onKeyDown={onKeyDown}
    >
      <div className="pane-bar">
        <span className="strong small">UPF 3.1 Power</span>
        {report && (
          <span className="status-pill mono small" data-testid="power-pst-pill">
            PST: {report.active_pst_state}
          </span>
        )}
        <span className="spacer" />
        <span className="muted mono small">{report?.upf_version ?? "UPF 3.1"}</span>
        <button
          type="button"
          className="ico-btn-bare"
          aria-label="Refresh power report"
          title="Refresh UPF power domains"
          onClick={onRefresh}
        >
          <RefreshIcon size={13} />
        </button>
      </div>

      <div className="pane-body feature-panel-body">
        {!report ? (
          <p className="empty small">No UPF power intent telemetry loaded.</p>
        ) : (
          <>
            <section className="panel-section" aria-label="Power domains">
              <div className="panel-section-title small strong">
                Power Domains ({report.domains.length})
              </div>
              <table className="apps-table mono small" aria-label="UPF power domains">
                <thead>
                  <tr>
                    <th>Domain</th>
                    <th>State</th>
                    <th>Supply / V</th>
                    <th>Isolation</th>
                    <th>Retention</th>
                    <th>X-Corrupt</th>
                  </tr>
                </thead>
                <tbody>
                  {report.domains.map((dom) => (
                    <tr key={dom.name} data-testid={`power-domain-${dom.name}`}>
                      <td className="strong">{dom.name}</td>
                      <td>
                        <span className={`status-pill ${stateBadgeClass(dom.state)}`}>
                          {dom.state}
                        </span>
                      </td>
                      <td>
                        {dom.supply_net} · {dom.voltage}
                      </td>
                      <td>{dom.isolation_strategy ?? "—"}</td>
                      <td>{dom.retention_strategy ?? "—"}</td>
                      <td className={dom.corrupted_signals > 0 ? "val-x strong" : "muted"}>
                        {dom.corrupted_signals}
                      </td>
                    </tr>
                  ))}
                </tbody>
              </table>
            </section>

            <section className="panel-section" aria-label="Power lint findings">
              <div className="panel-section-title small strong">
                Power-Lint Findings ({report.lint_findings.length})
              </div>
              {report.lint_findings.length === 0 ? (
                <p className="empty small">Zero UPF power-lint issues detected.</p>
              ) : (
                <table className="apps-table small" aria-label="UPF power lint findings">
                  <thead>
                    <tr>
                      <th>Sev</th>
                      <th>Code</th>
                      <th>Domain</th>
                      <th>Message</th>
                      <th>Location</th>
                    </tr>
                  </thead>
                  <tbody>
                    {report.lint_findings.map((f, idx) => (
                      <tr
                        key={f.id}
                        data-testid={`power-lint-${f.code}`}
                        data-kbd-active={idx === activeIdx ? "true" : undefined}
                        className={idx === activeIdx ? "kbd-row-active" : undefined}
                        onClick={() => setActiveIdx(idx)}
                      >
                        <td>
                          <span
                            className={`status-pill ${
                              f.severity === "error"
                                ? "pill-fail"
                                : f.severity === "warning"
                                  ? "pill-warn"
                                  : "pill-info"
                            }`}
                          >
                            {f.severity}
                          </span>
                        </td>
                        <td className="mono strong">{f.code}</td>
                        <td className="mono">{f.domain}</td>
                        <td>{f.message}</td>
                        <td className="mono">
                          {f.loc ? (
                            <button
                              type="button"
                              className="link mono small"
                              onClick={() => jumpLoc(f.loc)}
                            >
                              {f.loc}
                            </button>
                          ) : (
                            "—"
                          )}
                        </td>
                      </tr>
                    ))}
                  </tbody>
                </table>
              )}
            </section>
          </>
        )}
      </div>
    </div>
  );
}
