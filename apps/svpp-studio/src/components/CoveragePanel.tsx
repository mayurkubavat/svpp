// Dedicated Coverage & UCIS Panel:
// - RTL Code Coverage progress bars (Line, Branch, Toggle, FSM)
// - Functional Covergroups / Coverpoints / Bins / Crosses breakdown
// - `<100%` coverage hole filter toggle + UCIS XML export action

import { useMemo, useState } from "react";
import { useListKeyboardNav } from "../hooks/useListKeyboardNav";
import { DownloadIcon, RefreshIcon } from "./Icons";
import type { CoverageReportPayload } from "../types";

function pctColorClass(pct: number): string {
  if (pct >= 90) return "cov-bar-high";
  if (pct >= 65) return "cov-bar-mid";
  return "cov-bar-low";
}

export function CoveragePanel({
  report,
  knownSignals = [],
  onRefresh,
  onExportUcis,
  onAddSignalsToWave,
}: {
  report: CoverageReportPayload | null;
  knownSignals?: string[];
  onRefresh: () => void;
  onExportUcis?: () => Promise<{ saved: boolean; cancelled?: boolean; path: string | null }>;
  onAddSignalsToWave?: (paths: string[]) => void;
}) {
  const [holesOnly, setHolesOnly] = useState(false);
  const [exporting, setExporting] = useState(false);
  const [exportedNote, setExportedNote] = useState<string | null>(null);

  const resolveHoleSignals = (holeName: string): string[] => {
    const tokens = holeName
      .toLowerCase()
      .split(/[^a-z0-9]+/)
      .filter((t) => t.length >= 2 && t !== "cp" && t !== "cx" && t !== "cg");
    const matched = knownSignals.filter((sig) => {
      const low = sig.toLowerCase();
      return tokens.some((tok) => low.includes(tok));
    });
    if (matched.length > 0) return matched.slice(0, 4);
    return knownSignals.slice(0, 2);
  };

  const filteredGroups = useMemo(() => {
    if (!report || report.functional_pct == null) return [];
    if (!holesOnly) return report.covergroups;
    return report.covergroups
      .map((cg) => ({
        ...cg,
        coverpoints: cg.coverpoints
          .map((cp) => ({
            ...cp,
            bins: cp.bins.filter((b) => b.pct < 100),
          }))
          .filter((cp) => cp.pct < 100 || cp.bins.length > 0),
        crosses: cg.crosses.filter((x) => x.pct < 100),
      }))
      .filter((cg) => cg.pct < 100 || cg.coverpoints.length > 0 || cg.crosses.length > 0);
  }, [report, holesOnly]);

  const metrics = report
    ? [
        { key: "line", label: "Line", ...report.code_coverage.line },
        { key: "branch", label: "Branch", ...report.code_coverage.branch },
        { key: "toggle", label: "Toggle", ...report.code_coverage.toggle },
        { key: "fsm", label: "FSM", ...report.code_coverage.fsm },
      ]
    : [];

  const functional = report?.functional_pct != null && report.covergroups.length > 0;
  const measured = functional || metrics.some((m) => m.total > 0 && m.pct != null);
  const overall = measured && report?.source !== "waveform" ? report?.overall_pct : null;
  const canExport = measured && report?.ucis_available && !!(onExportUcis || report.ucis_xml_preview);

  const handleExportUcis = async () => {
    if (!canExport || !report || exporting) return;
    setExportedNote(null);
    setExporting(true);
    try {
      if (onExportUcis) {
        const result = await onExportUcis();
        setExportedNote(result.cancelled ? "Export canceled"
          : result.saved ? "Exported UCIS XML" : "Export failed");
      } else if (report.ucis_xml_preview) {
        // A browser can confirm a download request, but not a completed save.
        const blob = new Blob([report.ucis_xml_preview], { type: "application/xml" });
        const url = URL.createObjectURL(blob);
        try {
          const a = document.createElement("a");
          a.href = url;
          a.download = "svpp_coverage.ucis.xml";
          a.click();
          setExportedNote("UCIS download requested");
        } finally {
          URL.revokeObjectURL(url);
        }
      }
    } catch (e) {
      setExportedNote(`Export failed · ${String(e)}`);
    } finally {
      setExporting(false);
    }
  };

  const navCoverpoints = useMemo(
    () =>
      filteredGroups.flatMap((cg) =>
        cg.coverpoints.map((cp) => ({
          key: `${cg.name}::${cp.name}`,
          groupName: cg.name,
          cpName: cp.name,
        })),
      ),
    [filteredGroups],
  );

  const { activeIdx, setActiveIdx, onKeyDown } = useListKeyboardNav({
    items: navCoverpoints,
    onActivate: (item) => {
      if (!onAddSignalsToWave) return;
      const sigs = resolveHoleSignals(`${item.groupName}_${item.cpName}`);
      if (sigs.length > 0) onAddSignalsToWave(sigs);
    },
  });

  const activeCpKey = navCoverpoints[activeIdx]?.key ?? null;

  return (
    <div
      className="pane-column feature-panel"
      data-testid="coverage-panel"
      tabIndex={0}
      onKeyDown={(e) => { if (e.target === e.currentTarget) onKeyDown(e); }}
    >
      <div className="pane-bar">
        <span className="strong small">Coverage &amp; UCIS</span>
        {report && (
          <span className="status-pill mono small" data-testid="coverage-overall-pill">
            Overall {overall == null ? "Unavailable" : `${overall.toFixed(1)}%`}
          </span>
        )}
        <span className="spacer" />
        <label className="small hole-filter-toggle">
          <input
            type="checkbox"
            disabled={!functional}
            checked={functional && holesOnly}
            aria-label="Show coverage holes only (<100%)"
            data-testid="coverage-hole-filter"
            onChange={(e) => setHolesOnly(e.target.checked)}
          />
          <span>Holes (&lt;100%)</span>
        </label>
        <button
          type="button"
          className="btn small icon-label-btn"
          data-testid="coverage-export-ucis"
          disabled={!canExport || exporting}
          onClick={handleExportUcis}
          title="Export unified UCIS XML report"
        >
          <DownloadIcon size={13} />
          <span>{exporting ? "Exporting…" : "Export UCIS"}</span>
        </button>
        <button
          type="button"
          className="ico-btn-bare"
          aria-label="Refresh coverage"
          title="Refresh coverage telemetry"
          onClick={onRefresh}
        >
          <RefreshIcon size={13} />
        </button>
      </div>

      <div className="pane-body feature-panel-body">
        {report?.source === "waveform" && (
          <div className="evidence-note small">
            <strong>Waveform only</strong>
            <span>Toggle counts use recorded bit transitions. Overall and code coverage require simulation data.</span>
          </div>
        )}
        {exportedNote && (
          <div role="status" className="panel-toast small mono" data-testid="coverage-export-toast">
            {exportedNote}
          </div>
        )}

        {!report ? (
          <p className="empty small">No coverage report loaded yet.</p>
        ) : (
          <>
            <section className="panel-section" aria-label="RTL code coverage">
              <div className="panel-section-title small strong">RTL Code Coverage</div>
              <div className="cov-grid">
                {metrics.map((m) => (
                  <div key={m.key} className="cov-card" data-testid={`cov-metric-${m.key}`}>
                    <div className="cov-card-head small">
                      <span className="strong">{m.label}</span>
                      <span className="mono">
                        {m.total > 0 && m.pct != null
                          ? `${m.pct.toFixed(1)}% (${m.covered}/${m.total})` : "Unavailable"}
                      </span>
                    </div>
                    {m.total > 0 && m.pct != null && (
                      <div className="cov-progress-track" role="progressbar" aria-label={m.label}
                        aria-valuenow={m.pct} aria-valuemin={0} aria-valuemax={100}>
                        <div
                          className={`cov-progress-fill ${pctColorClass(m.pct)}`}
                          style={{ width: `${Math.min(100, Math.max(0, m.pct))}%` }}
                        />
                      </div>
                    )}
                  </div>
                ))}
              </div>
            </section>

            <section className="panel-section" aria-label="Covergroups">
              <div className="panel-section-title small strong">
                Covergroups {functional && `(${report.functional_pct?.toFixed(1)}%)`}
              </div>
              {!functional ? (
                <p className="empty small">No functional coverage was recorded for this run.</p>
              ) : filteredGroups.length === 0 ? (
                <p className="empty small">
                  {holesOnly
                    ? "No coverage holes (<100%) in functional covergroups."
                    : "No functional covergroups registered in this design."}
                </p>
              ) : (
                filteredGroups.map((cg) => (
                  <div key={cg.name} className="cov-group-card" data-testid={`cov-group-${cg.name}`}>
                    <div className="cov-card-head small">
                      <span className="mono strong">{cg.name}</span>
                      <span className="muted mono">{cg.samples} samples</span>
                      <span className="spacer" />
                      <span className="mono strong">{cg.pct.toFixed(1)}%</span>
                    </div>
                    {cg.coverpoints.map((cp) => {
                      const missedBins = cp.bins.filter((b) => b.pct < 100).length;
                      const cpKey = `${cg.name}::${cp.name}`;
                      const cpIdx = navCoverpoints.findIndex((n) => n.key === cpKey);
                      const isActive = cpKey === activeCpKey;
                      return (
                        <div
                          key={cp.name}
                          className={`cov-cp-block ${isActive ? "kbd-row-active" : ""}`}
                          data-kbd-active={isActive ? "true" : undefined}
                          onClick={() => {
                            if (cpIdx >= 0) setActiveIdx(cpIdx);
                          }}
                        >
                          <div className="cov-cp-head small mono">
                            <span>
                              {cp.name}
                              {missedBins > 0 ? ` · impact:${missedBins}` : ""}
                            </span>
                            <span style={{ display: "inline-flex", alignItems: "center", gap: 6 }}>
                              <span>{cp.pct.toFixed(1)}%</span>
                              {cp.pct < 100 && onAddSignalsToWave && (
                                <button
                                  type="button"
                                  className="btn small mono"
                                  data-testid={`cov-hole-add-wave-${cg.name}-${cp.name}`}
                                  title={`Add related witness signals for ${cp.name} to Waveform`}
                                  onClick={() => {
                                    const sigs = resolveHoleSignals(`${cg.name}_${cp.name}`);
                                    if (sigs.length > 0) onAddSignalsToWave(sigs);
                                  }}
                                >
                                  + Wave
                                </button>
                              )}
                            </span>
                          </div>
                          <div className="cov-bins-list">
                            {cp.bins.map((b) => (
                              <span
                                key={b.name}
                                data-testid={`cov-bin-${cp.name}-${b.name}`}
                                className={`cov-bin-chip mono small ${b.pct < 100 ? "bin-hole" : "bin-hit"} ${b.illegal ? "bin-illegal" : ""}`}
                              >
                                {b.name}: {b.hits}/{b.goal}
                              </span>
                            ))}
                          </div>
                        </div>
                      );
                    })}
                    {cg.crosses.length > 0 && (
                      <div className="cov-crosses">
                        {cg.crosses.map((x) => {
                          const holeEffect = Math.max(0, x.total - x.covered) * 2;
                          return (
                            <div key={x.name} className="cov-cp-head small mono">
                              <span>
                                cross {x.name}
                                {holeEffect > 0 ? ` · hole-effect:${holeEffect}` : ""}
                              </span>
                              <span style={{ display: "inline-flex", alignItems: "center", gap: 6 }}>
                                <span>
                                  {x.total > 0 ? `${x.pct.toFixed(1)}% (${x.covered}/${x.total})` : "Unavailable"}
                                </span>
                                {x.total > 0 && x.pct < 100 && onAddSignalsToWave && (
                                  <button
                                    type="button"
                                    className="btn small mono"
                                    data-testid={`cov-cross-add-wave-${cg.name}-${x.name}`}
                                    title={`Add witness signals for cross ${x.name} to Waveform`}
                                    onClick={() => {
                                      const sigs = resolveHoleSignals(`${cg.name}_${x.name}`);
                                      if (sigs.length > 0) onAddSignalsToWave(sigs);
                                    }}
                                  >
                                    + Wave
                                  </button>
                                )}
                              </span>
                            </div>
                          );
                        })}
                      </div>
                    )}
                  </div>
                ))
              )}
            </section>
          </>
        )}
      </div>
    </div>
  );
}
