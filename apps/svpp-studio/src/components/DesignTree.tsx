// Filterable hierarchical scope & signal tree with bit widths,
// live 4-state value badges @ C1 (X red, Z amber, 1 emerald, 0 cyan),
// HTML5 Drag-and-Drop (individual signals, buses, or whole scopes -> TraceView),
// double-click & compact hover `+` add to waveform, Cone, X-Origin, and What-If/Force.

import { useMemo, useState } from "react";
import { PlusIcon } from "./Icons";
import type { ScopeNode, SignalSummary } from "../types";

export const DND_SIGNALS_MIME = "application/x-svpp-signals";

function compactTreeValue(sig: SignalSummary): string {
  const v = sig.value_at_c1.trim();
  if (sig.width <= 1) return v;
  const binMatch = v.match(/^(\d+)'[bB]([01xXzZ_]+)$/);
  if (binMatch) {
    const bits = binMatch[2].replace(/_/g, "").toLowerCase();
    if (bits.length > 0 && bits.split("").every((c) => c === "x")) return `${sig.width}'hx`;
    if (bits.length > 0 && bits.split("").every((c) => c === "z")) return `${sig.width}'hz`;
  }
  const hexMatch = v.match(/^(\d+)'[hH]([0-9a-fA-FxXzZ_]+)$/);
  if (hexMatch) {
    const digits = hexMatch[2].replace(/_/g, "").toLowerCase();
    if (digits.length > 0 && digits.split("").every((c) => c === "x")) return `${sig.width}'hx`;
    if (digits.length > 0 && digits.split("").every((c) => c === "z")) return `${sig.width}'hz`;
  }
  return v;
}

function valueClass(sig: SignalSummary): string {
  if (sig.has_x) return "val-x";
  if (sig.has_z) return "val-z";
  if (sig.value_at_c1.endsWith("'b1") || sig.value_at_c1 === "1") return "val-one";
  return "val-zero";
}

function attachDragPayload(e: React.DragEvent, paths: string[]) {
  const payload = JSON.stringify(paths);
  try {
    e.dataTransfer.setData(DND_SIGNALS_MIME, payload);
    e.dataTransfer.setData("text/plain", paths.join("\n"));
    e.dataTransfer.effectAllowed = "copy";
  } catch {
    // jsdom / constrained drag environments may omit setData
  }
}

export function DesignTree({
  scopes,
  selectedSignal,
  c1,
  simAvailable,
  onSelectSignal,
  onToggleWatch,
  onAddSignals,
  onRunCone,
  onRunXOrigin,
  onOpenWhatIf,
}: {
  scopes: ScopeNode[];
  selectedSignal: string | null;
  c1: number | null;
  simAvailable?: boolean;
  onSelectSignal: (path: string) => void;
  onToggleWatch: (path: string) => void;
  onAddSignals?: (paths: string[]) => void;
  onRunCone: (path: string) => void;
  onRunXOrigin: (path: string) => void;
  onOpenWhatIf?: (path: string) => void;
}) {
  const [filter, setFilter] = useState("");
  const [collapsed, setCollapsed] = useState<Record<string, boolean>>({});

  const filteredScopes = useMemo(() => {
    const q = filter.trim().toLowerCase();
    if (!q) return scopes;
    return scopes
      .map((sc) => ({
        scope: sc.scope,
        signals: sc.signals.filter(
          (s) =>
            s.path.toLowerCase().includes(q) ||
            s.name.toLowerCase().includes(q) ||
            s.value_at_c1.toLowerCase().includes(q),
        ),
      }))
      .filter((sc) => sc.signals.length > 0);
  }, [scopes, filter]);

  const totalSignals = scopes.reduce((acc, s) => acc + s.signals.length, 0);

  const addSignalPaths = (paths: string[]) => {
    if (paths.length === 0) return;
    if (onAddSignals) {
      onAddSignals(paths);
    } else {
      for (const p of paths) onToggleWatch(p);
    }
  };

  return (
    <div className="pane-column" data-testid="design-tree">
      <div className="pane-bar">
        <input
          className="pane-filter mono small"
          type="search"
          placeholder="Filter signals or scopes…"
          aria-label="Filter signals or scopes"
          value={filter}
          onChange={(e) => setFilter(e.target.value)}
        />
        <span className="muted small mono" title="Total signals in WaveDb">
          {totalSignals} sigs
        </span>
      </div>

      <div className="pane-body tree-scroll" role="tree" aria-label="Design hierarchy">
        {filteredScopes.length === 0 ? (
          <p className="empty small">No matching signals.</p>
        ) : (
          filteredScopes.map((sc) => {
            const isClosed = !!collapsed[sc.scope];
            const scopePaths = sc.signals.map((s) => s.path);
            return (
              <div key={sc.scope} className="tree-scope" role="treeitem" aria-expanded={!isClosed}>
                <div
                  className="tree-scope-head-wrap"
                  draggable
                  data-testid={`tree-scope-${sc.scope}`}
                  onDragStart={(e) => attachDragPayload(e, scopePaths)}
                >
                  <button
                    type="button"
                    className="tree-scope-head"
                    onClick={() =>
                      setCollapsed((prev) => ({ ...prev, [sc.scope]: !prev[sc.scope] }))
                    }
                  >
                    <span className="tree-caret">{isClosed ? "▸" : "▾"}</span>
                    <span className="mono strong ellipsis">{sc.scope}</span>
                    <span className="spacer" />
                    <span className="muted small mono">{sc.signals.length}</span>
                  </button>
                  <button
                    type="button"
                    className="tree-add-btn"
                    aria-label={`Add scope ${sc.scope} to waveform`}
                    data-testid={`tree-add-scope-${sc.scope}`}
                    title={`Add all ${sc.signals.length} signals in ${sc.scope} to waveform (or drag scope)`}
                    onClick={(e) => {
                      e.stopPropagation();
                      addSignalPaths(scopePaths);
                    }}
                  >
                    <PlusIcon size={12} />
                  </button>
                </div>

                {!isClosed && (
                  <div className="tree-signals" role="group">
                    {sc.signals.map((sig) => (
                      <div
                        key={sig.path}
                        draggable
                        data-testid={`tree-sig-${sig.path}`}
                        className={`tree-sig-row ${sig.in_cone ? "in-cone" : ""} ${selectedSignal === sig.path ? "selected" : ""}`}
                        onDragStart={(e) => attachDragPayload(e, [sig.path])}
                        onClick={() => onSelectSignal(sig.path)}
                        onDoubleClick={() => addSignalPaths([sig.path])}
                        onContextMenu={(e) => {
                          if (!simAvailable || !onOpenWhatIf) return;
                          e.preventDefault();
                          onSelectSignal(sig.path);
                          onOpenWhatIf(sig.path);
                        }}
                      >
                        <button
                          type="button"
                          className={`pin-btn ${sig.watched ? "pinned" : ""}`}
                          title={sig.watched ? "Unpin from waveform" : "Pin to waveform"}
                          aria-label={`${sig.watched ? "Unpin" : "Pin"} ${sig.path}`}
                          onClick={(e) => {
                            e.stopPropagation();
                            onToggleWatch(sig.path);
                          }}
                        >
                          {sig.watched ? "●" : "○"}
                        </button>

                        <span className="tree-sig-name mono ellipsis" title={`${sig.path} (drag or double-click to add)`}>
                          {sig.name}
                          {sig.width > 1 && (
                            <span className="sig-width muted">[{sig.width - 1}:0]</span>
                          )}
                        </span>

                        <span
                          className={`val-badge mono ${valueClass(sig)}`}
                          title={`${sig.value_at_c1} @ C1=${c1 ?? "end"}`}
                        >
                          {compactTreeValue(sig)}
                        </span>

                        <div className="tree-sig-actions">
                          <button
                            type="button"
                            className="mini-btn tree-hover-add"
                            aria-label={`Add ${sig.path} to waveform`}
                            data-testid={`tree-add-${sig.path}`}
                            title={`Add ${sig.path} to waveform`}
                            onClick={(e) => {
                              e.stopPropagation();
                              addSignalPaths([sig.path]);
                            }}
                          >
                            +
                          </button>
                          <button
                            type="button"
                            className="mini-btn"
                            title={`Compute active_driver_cone for ${sig.path}`}
                            onClick={(e) => {
                              e.stopPropagation();
                              onRunCone(sig.path);
                            }}
                          >
                            Cone
                          </button>
                          <button
                            type="button"
                            className={`mini-btn ${sig.has_x ? "mini-danger" : ""}`}
                            title={`Trace find_x_origin for ${sig.path}`}
                            onClick={(e) => {
                              e.stopPropagation();
                              onRunXOrigin(sig.path);
                            }}
                          >
                            X?
                          </button>
                          {simAvailable && onOpenWhatIf && (
                            <button
                              type="button"
                              className="mini-btn"
                              title={`Run counterfactual what_if force probe on ${sig.path}`}
                              aria-label={`What-If ${sig.path}`}
                              onClick={(e) => {
                                e.stopPropagation();
                                onSelectSignal(sig.path);
                                onOpenWhatIf(sig.path);
                              }}
                            >
                              W?
                            </button>
                          )}
                        </div>
                      </div>
                    ))}
                  </div>
                )}
              </div>
            );
          })
        )}
      </div>
    </div>
  );
}
