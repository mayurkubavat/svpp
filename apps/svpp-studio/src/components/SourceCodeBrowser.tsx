import { useEffect, useMemo, useRef, useState } from "react";
import { createPortal } from "react-dom";
import type {
  CodeTraceAction,
  CodeTraceHit,
  CodeTraceResult,
  SourceOutlineFile,
  SourceOutlinePayload,
} from "../types";

function basename(path: string): string {
  const idx = Math.max(path.lastIndexOf("/"), path.lastIndexOf("\\"));
  return idx >= 0 ? path.slice(idx + 1) : path;
}

function unitKindBadge(kind: string): string {
  switch (kind) {
    case "module":
      return "mod";
    case "interface":
      return "if";
    case "package":
      return "pkg";
    case "class":
      return "cls";
    case "program":
      return "prg";
    default:
      return kind.slice(0, 3);
  }
}

/** Sidebar file and module/signal outline tree for navigating attached RTL sources. */
export function SourceBrowserSidebar({
  outline,
  sourceFiles,
  activeFile,
  onSelectLocation,
  onAttachSources,
}: {
  outline: SourceOutlinePayload | null;
  sourceFiles: string[];
  activeFile: string | null;
  onSelectLocation: (file: string, line: number) => void;
  onAttachSources?: (kind: "folder" | "file") => void;
}) {
  const [query, setQuery] = useState("");
  const [expandedFiles, setExpandedFiles] = useState<Record<string, boolean>>({});
  const [expandedUnits, setExpandedUnits] = useState<Record<string, boolean>>({});

  const files: SourceOutlineFile[] = useMemo(() => {
    if (outline && outline.files.length > 0) {
      return outline.files;
    }
    return sourceFiles.map((fp) => ({
      path: fp,
      name: basename(fp),
      dir: fp.includes("/") ? (fp.split("/").slice(-2, -1)[0] ?? "") : "",
      line_count: 0,
      units: [],
    }));
  }, [outline, sourceFiles]);

  const q = query.trim().toLowerCase();

  const filteredFiles = useMemo(() => {
    if (!q) return files;
    return files
      .map((f) => {
        const fileHit =
          f.name.toLowerCase().includes(q) ||
          f.dir.toLowerCase().includes(q) ||
          f.path.toLowerCase().includes(q);
        const matchedUnits = f.units
          .map((u) => {
            const unitHit = u.name.toLowerCase().includes(q);
            const matchedSigs = u.signals.filter((s) => s.name.toLowerCase().includes(q));
            if (fileHit || unitHit) return u;
            if (matchedSigs.length > 0) return { ...u, signals: matchedSigs };
            return null;
          })
          .filter((u): u is NonNullable<typeof u> => u !== null);
        if (fileHit || matchedUnits.length > 0) {
          return { ...f, units: fileHit && matchedUnits.length === 0 ? f.units : matchedUnits };
        }
        return null;
      })
      .filter((f): f is SourceOutlineFile => f !== null);
  }, [files, q]);

  const toggleFile = (path: string) =>
    setExpandedFiles((prev) => ({ ...prev, [path]: !(prev[path] ?? path === activeFile) }));

  const toggleUnit = (key: string) =>
    setExpandedUnits((prev) => ({ ...prev, [key]: !prev[key] }));

  return (
    <aside className="source-browser-sidebar" data-testid="source-code-browser" aria-label="svSource Code Browser">
      <div className="source-browser-search">
        <input
          type="text"
          className="source-browser-input mono small"
          data-testid="source-browser-filter"
          placeholder="Filter files, modules, signals…"
          aria-label="Filter source files and symbols"
          value={query}
          onChange={(e) => setQuery(e.target.value)}
        />
      </div>
      <div className="source-browser-list">
        {filteredFiles.length === 0 ? (
          <div className="source-browser-empty small muted">No matching files or symbols</div>
        ) : (
          filteredFiles.map((f) => {
            const isActive = f.path === activeFile;
            const isExpanded = q.length > 0 || (expandedFiles[f.path] ?? isActive);
            const hasUnits = f.units.length > 0;
            return (
              <div key={f.path} className="source-browser-file-group">
                <div className={`source-browser-row ${isActive ? "active" : ""}`}>
                  {hasUnits ? (
                    <button
                      type="button"
                      className="source-browser-twisty"
                      aria-label={isExpanded ? `Collapse ${f.name}` : `Expand ${f.name}`}
                      onClick={() => toggleFile(f.path)}
                    >
                      {isExpanded ? "▾" : "▸"}
                    </button>
                  ) : (
                    <span className="source-browser-twisty-pad" />
                  )}
                  <button
                    type="button"
                    className="source-browser-file-btn mono ellipsis"
                    title={f.path}
                    onClick={() => onSelectLocation(f.path, 1)}
                  >
                    {f.dir && <span className="source-browser-dir">{f.dir}/</span>}
                    <span>{f.name}</span>
                  </button>
                </div>
                {hasUnits && isExpanded && (
                  <div className="source-browser-units">
                    {f.units.map((u) => {
                      const uKey = `${f.path}::${u.name}:${u.line}`;
                      const uOpen = q.length > 0 || (expandedUnits[uKey] ?? false);
                      return (
                        <div key={uKey} className="source-browser-unit">
                          <div className="source-browser-row source-browser-unit-row">
                            {u.signals.length > 0 ? (
                              <button
                                type="button"
                                className="source-browser-twisty"
                                aria-label={uOpen ? `Collapse ${u.name}` : `Expand ${u.name}`}
                                onClick={() => toggleUnit(uKey)}
                              >
                                {uOpen ? "▾" : "▸"}
                              </button>
                            ) : (
                              <span className="source-browser-twisty-pad" />
                            )}
                            <button
                              type="button"
                              className="source-browser-unit-btn mono ellipsis"
                              title={`${u.kind} ${u.name} (${f.name}:${u.line})${
                                u.instance_scopes.length > 0
                                  ? `\nInstances: ${u.instance_scopes.join(", ")}`
                                  : ""
                              }`}
                              onClick={() => onSelectLocation(f.path, u.line)}
                            >
                              <span className={`source-kind-badge kind-${u.kind}`}>
                                {unitKindBadge(u.kind)}
                              </span>
                              <span className="ellipsis">{u.name}</span>
                            </button>
                          </div>
                          {uOpen && u.signals.length > 0 && (
                            <div className="source-browser-signals">
                              {u.signals.slice(0, 80).map((sd) => (
                                <button
                                  key={`${uKey}:${sd.name}:${sd.line}`}
                                  type="button"
                                  className="source-browser-sig-btn mono ellipsis"
                                  title={`${sd.direction} ${sd.name} :${sd.line}`}
                                  onClick={() => onSelectLocation(f.path, sd.line)}
                                >
                                  <span className={`source-dir-dot dir-${sd.direction}`} />
                                  <span className="ellipsis">{sd.name}</span>
                                  <span className="source-sig-line">:{sd.line}</span>
                                </button>
                              ))}
                            </div>
                          )}
                        </div>
                      );
                    })}
                  </div>
                )}
              </div>
            );
          })
        )}
      </div>
      {onAttachSources && (
        <div className="source-browser-footer">
          <button
            type="button"
            className="source-browser-attach-btn"
            onClick={() => onAttachSources("folder")}
            title="Attach an RTL folder onto the current waveform"
          >
            + RTL Folder
          </button>
          <button
            type="button"
            className="source-browser-attach-btn"
            onClick={() => onAttachSources("file")}
            title="Attach a .f filelist or .sv file onto the current waveform"
          >
            + Filelist
          </button>
        </div>
      )}
    </aside>
  );
}

/** Results strip displaying driver, load, or declaration trace hits in `svSource`. */
export function SourceTraceResultsStrip({
  trace,
  activeFile,
  activeLine,
  onJumpHit,
  onClose,
}: {
  trace: CodeTraceResult;
  activeFile: string | null;
  activeLine: number;
  onJumpHit: (hit: CodeTraceHit) => void;
  onClose?: () => void;
}) {
  const [selectedIdx, setSelectedIdx] = useState(0);
  const hits = trace.hits.length > 0 ? trace.hits : trace.declaration ? [trace.declaration] : [];

  useEffect(() => {
    setSelectedIdx(0);
  }, [trace.action, trace.symbol, trace.query_time, trace.count]);

  const stepHit = (delta: -1 | 1) => {
    if (hits.length === 0) return;
    const next = (selectedIdx + delta + hits.length) % hits.length;
    setSelectedIdx(next);
    const h = hits[next];
    if (h) onJumpHit(h);
  };

  const modeLabel =
    trace.action === "loads"
      ? "LOADS"
      : trace.action === "declaration"
        ? "DECL"
        : "DRIVERS";

  return (
    <div className="source-trace-strip" data-testid="source-trace-strip">
      <div className="source-trace-strip-bar">
        <span className={`source-trace-mode mode-${trace.action}`}>{modeLabel}</span>
        <span className="source-trace-title mono ellipsis" title={trace.resolved_signal ?? trace.symbol}>
          {trace.resolved_signal ?? trace.symbol}
        </span>
        {trace.value_at_time && (
          <span className="source-trace-val mono">= {trace.value_at_time}</span>
        )}
        <span className="source-trace-count mono">
          {hits.length} hit{hits.length === 1 ? "" : "s"} @ t={trace.query_time}
        </span>
        <div className="source-trace-nav">
          {hits.length > 1 && (
            <>
              <button
                type="button"
                className="source-trace-nav-btn"
                title="Previous trace hit"
                onClick={() => stepHit(-1)}
              >
                ◀
              </button>
              <button
                type="button"
                className="source-trace-nav-btn"
                title="Next trace hit"
                onClick={() => stepHit(1)}
              >
                ▶
              </button>
            </>
          )}
          {onClose && (
            <button
              type="button"
              className="source-trace-nav-btn"
              title="Close trace results"
              aria-label="Close trace results"
              onClick={onClose}
            >
              ×
            </button>
          )}
        </div>
      </div>
      <div className="source-trace-hits">
        {hits.length === 0 ? (
          <div className="source-trace-empty small muted">
            No {trace.action} sites found in attached sources for {trace.symbol}.
          </div>
        ) : (
          hits.map((h, idx) => {
            const isCurrent =
              idx === selectedIdx || (h.file === activeFile && h.line === activeLine);
            const kindBadge =
              h.kind === "driver"
                ? "DRV"
                : h.kind === "load"
                  ? "LOAD"
                  : h.kind === "port_conn"
                    ? "PORT"
                    : "DECL";
            return (
              <button
                key={`${h.kind}-${h.file}-${h.line}-${idx}`}
                type="button"
                className={`source-trace-hit-row mono ${isCurrent ? "active" : ""}`}
                data-testid={`source-trace-hit-${idx}`}
                onClick={() => {
                  setSelectedIdx(idx);
                  onJumpHit(h);
                }}
              >
                <span className={`source-hit-badge hit-${h.kind}`}>{kindBadge}</span>
                <span className="source-hit-proc">{h.process_kind}</span>
                <span className="source-hit-loc">
                  {basename(h.file)}:{h.line}
                </span>
                {h.value && (
                  <span
                    className={`source-hit-val ${
                      h.has_x ? "val-x" : h.has_z ? "val-z" : ""
                    }`}
                  >
                    {h.value}
                  </span>
                )}
                <span className="source-hit-snippet ellipsis">{h.snippet}</span>
              </button>
            );
          })
        )}
      </div>
    </div>
  );
}

/** Position and resolved token metadata for the `svSource` right-click menu. */
export interface SourceContextMenuState {
  x: number;
  y: number;
  token: string;
  line: number;
  resolvedPath: string | null;
  valueAtC1: string | null;
}

/** Portal context menu offering driver/load/declaration trace and breakpoint actions in `svSource`. */
export function SourceContextMenu({
  menu,
  file,
  c1,
  onClose,
  onTraceCodeSymbol,
  onTraceXOrigin,
  onAddSignalToWave,
  onToggleLineBreakpoint,
}: {
  menu: SourceContextMenuState | null;
  file: string | null;
  c1: number | null;
  onClose: () => void;
  onTraceCodeSymbol?: (action: CodeTraceAction, symbol: string, file: string | null, line: number) => void;
  onTraceXOrigin?: (signal: string) => void;
  onAddSignalToWave?: (path: string) => void;
  onToggleLineBreakpoint?: (file: string, line: number) => void;
}) {
  const menuRef = useRef<HTMLDivElement>(null);

  useEffect(() => {
    if (!menu) return;
    const onPointerDown = (e: MouseEvent) => {
      if (menuRef.current && !menuRef.current.contains(e.target as Node)) {
        onClose();
      }
    };
    const onKey = (e: KeyboardEvent) => {
      if (e.key === "Escape") {
        e.preventDefault();
        onClose();
      }
    };
    window.addEventListener("mousedown", onPointerDown, true);
    window.addEventListener("keydown", onKey, true);
    return () => {
      window.removeEventListener("mousedown", onPointerDown, true);
      window.removeEventListener("keydown", onKey, true);
    };
  }, [menu, onClose]);

  if (!menu) return null;

  const left = Math.min(menu.x, Math.max(8, window.innerWidth - 250));
  const top = Math.min(menu.y, Math.max(8, window.innerHeight - 230));
  const hasToken = menu.token.length > 0;
  const targetSignal = menu.resolvedPath ?? menu.token;

  return createPortal(
    <div
      ref={menuRef}
      className="source-context-menu"
      data-testid="source-context-menu"
      role="menu"
      style={{ left, top }}
    >
      <div className="source-ctx-header mono">
        <span className="ellipsis">{hasToken ? menu.token : `Line ${menu.line}`}</span>
        {menu.valueAtC1 && <span className="source-ctx-val">= {menu.valueAtC1}</span>}
      </div>
      {hasToken && onTraceCodeSymbol && (
        <>
          <button
            type="button"
            role="menuitem"
            className="source-ctx-item"
            data-testid="source-ctx-trace-drivers"
            onClick={() => {
              onTraceCodeSymbol("drivers", menu.token, file, menu.line);
              onClose();
            }}
          >
            <span>Trace Drivers {c1 !== null ? `(@ C1)` : ""}</span>
            <kbd>⌥D</kbd>
          </button>
          <button
            type="button"
            role="menuitem"
            className="source-ctx-item"
            data-testid="source-ctx-trace-loads"
            onClick={() => {
              onTraceCodeSymbol("loads", menu.token, file, menu.line);
              onClose();
            }}
          >
            <span>Trace Loads (Fan-Out)</span>
            <kbd>⌥L</kbd>
          </button>
          <button
            type="button"
            role="menuitem"
            className="source-ctx-item"
            data-testid="source-ctx-go-decl"
            onClick={() => {
              onTraceCodeSymbol("declaration", menu.token, file, menu.line);
              onClose();
            }}
          >
            <span>Go to Declaration</span>
            <kbd>F12</kbd>
          </button>
        </>
      )}
      {hasToken && menu.resolvedPath && onTraceXOrigin && (
        <button
          type="button"
          role="menuitem"
          className="source-ctx-item"
          data-testid="source-ctx-trace-x"
          onClick={() => {
            onTraceXOrigin(menu.resolvedPath!);
            onClose();
          }}
        >
          <span>Trace X-Origin</span>
          <kbd>X</kbd>
        </button>
      )}
      <div className="source-ctx-sep" />
      {hasToken && menu.resolvedPath && onAddSignalToWave && (
        <button
          type="button"
          role="menuitem"
          className="source-ctx-item"
          data-testid="source-ctx-add-wave"
          onClick={() => {
            onAddSignalToWave(targetSignal);
            onClose();
          }}
        >
          <span>Add to svWave</span>
          <kbd>⌃W</kbd>
        </button>
      )}
      {file && onToggleLineBreakpoint && (
        <button
          type="button"
          role="menuitem"
          className="source-ctx-item"
          data-testid="source-ctx-toggle-bp"
          onClick={() => {
            onToggleLineBreakpoint(file, menu.line);
            onClose();
          }}
        >
          <span>Toggle Line Breakpoint (:{menu.line})</span>
          <kbd>F9</kbd>
        </button>
      )}
    </div>,
    document.body,
  );
}
