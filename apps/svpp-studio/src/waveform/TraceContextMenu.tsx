// Portal-Rendered svWave Right-Click Trace Context Menu (z-index: 10000, viewport-clamped).

import { useEffect, useLayoutEffect, useRef, useState } from "react";
import { createPortal } from "react-dom";
import type {
  Radix,
  SignalTraceRow,
  TraceGroup,
  TraceRowHeight,
  TraceSignalConfig,
} from "../types";
import { BUILTIN_DECODERS } from "./decoders";
import { TRACE_COLOR_PRESETS } from "./formatters";

/** Props for {@link TraceContextMenu}. */
export interface TraceContextMenuProps {
  x: number;
  y: number;
  row: SignalTraceRow;
  cfg: TraceSignalConfig;
  globalRadix: Radix;
  isExpanded: boolean;
  isRefClock?: boolean;
  traceGroups: readonly TraceGroup[];
  onClose: () => void;
  onSetSignalConfig?: (path: string, partial: Partial<TraceSignalConfig>) => void;
  onToggleExpandBus?: (path: string) => void;
  onSetRefClock?: (signal: string | null) => void;
  onRunCone: (path: string) => void;
  onTraceLoads?: (path: string) => void;
  onRunXOrigin: (path: string) => void;
  onWhyValue?: (path: string) => void;
  onOpenForce?: (path: string) => void;
  onGoToSource?: (path: string) => void;
  onAssignSignalGroup?: (path: string, groupId: string | null) => void;
  onCreateGroup?: (name: string, initialSignal?: string, parentId?: string | null) => string;
  onRemoveSignal: (path: string) => void;
}

const RADIX_OPTIONS: readonly { id: Radix; label: string }[] = [
  { id: "hex", label: "Hex" },
  { id: "bin", label: "Binary" },
  { id: "dec", label: "Unsigned" },
  { id: "signed", label: "Signed" },
  { id: "oct", label: "Octal" },
  { id: "ascii", label: "ASCII" },
];

const HEIGHT_OPTIONS: readonly { id: TraceRowHeight; label: string }[] = [
  { id: "compact", label: "Compact (22px)" },
  { id: "normal", label: "Normal (28px)" },
  { id: "tall", label: "Tall (44px)" },
];

/**
 * Portal-rendered right-click context menu for an `svWave` signal trace.
 *
 * Exposes radix, display mode, value decoder, row height, color preset, bus
 * expansion, reference clock, causal cone/X-origin/loads, and group actions.
 */
export function TraceContextMenu({
  x,
  y,
  row,
  cfg,
  globalRadix,
  isExpanded,
  isRefClock = false,
  traceGroups,
  onClose,
  onSetSignalConfig,
  onToggleExpandBus,
  onSetRefClock,
  onRunCone,
  onTraceLoads,
  onRunXOrigin,
  onWhyValue,
  onOpenForce,
  onGoToSource,
  onAssignSignalGroup,
  onCreateGroup,
  onRemoveSignal,
}: TraceContextMenuProps) {
  const menuRef = useRef<HTMLDivElement>(null);
  const [pos, setPos] = useState<{ left: number; top: number }>({ left: x, top: y });

  useLayoutEffect(() => {
    const el = menuRef.current;
    const vw = typeof window !== "undefined" ? window.innerWidth : 1280;
    const vh = typeof window !== "undefined" ? window.innerHeight : 800;
    const rect = el?.getBoundingClientRect();
    const w = rect && rect.width > 0 ? rect.width : 264;
    const h = rect && rect.height > 0 ? rect.height : 460;
    const left = Math.max(8, Math.min(x, Math.max(8, vw - w - 8)));
    const top = Math.max(8, Math.min(y, Math.max(8, vh - h - 8)));
    setPos({ left, top });
  }, [x, y]);

  useEffect(() => {
    // Auto-focus first actionable item when the context menu opens
    const firstBtn = menuRef.current?.querySelector<HTMLButtonElement>(
      'button[role="menuitem"]:not(:disabled), button:not(:disabled)',
    );
    firstBtn?.focus();

    const onPointerDown = (e: Event) => {
      const target = e.target instanceof Node ? e.target : null;
      if (menuRef.current && target && menuRef.current.contains(target)) return;
      onClose();
    };
    const onKeyDown = (e: KeyboardEvent) => {
      if (e.key === "Escape") {
        e.preventDefault();
        e.stopPropagation();
        onClose();
        return;
      }
      const root = menuRef.current;
      if (!root) return;
      const items = Array.from(
        root.querySelectorAll<HTMLButtonElement>("button:not(:disabled)"),
      );
      if (items.length === 0) return;
      const activeIdx = items.indexOf(document.activeElement as HTMLButtonElement);

      if (e.key === "ArrowDown" || e.key === "ArrowRight") {
        e.preventDefault();
        e.stopPropagation();
        const next = items[(activeIdx + 1 + items.length) % items.length];
        next?.focus();
        return;
      }
      if (e.key === "ArrowUp" || e.key === "ArrowLeft") {
        e.preventDefault();
        e.stopPropagation();
        const prev = items[(activeIdx <= 0 ? items.length - 1 : activeIdx - 1)];
        prev?.focus();
        return;
      }
      if (e.key === "Home") {
        e.preventDefault();
        e.stopPropagation();
        items[0]?.focus();
        return;
      }
      if (e.key === "End") {
        e.preventDefault();
        e.stopPropagation();
        items[items.length - 1]?.focus();
        return;
      }
      if ((e.key === "Enter" || e.key === " ") && activeIdx >= 0) {
        e.preventDefault();
        e.stopPropagation();
        items[activeIdx]?.click();
        return;
      }
      // Single-letter quick radix selection inside the open trace menu (h/b/u/d/s/o/a)
      if (!e.metaKey && !e.ctrlKey && !e.altKey) {
        const radixMap: Record<string, Radix> = {
          h: "hex",
          b: "bin",
          u: "dec",
          d: "dec",
          s: "signed",
          o: "oct",
          a: "ascii",
        };
        const r = radixMap[e.key.toLowerCase()];
        if (r && row) {
          e.preventDefault();
          e.stopPropagation();
          onSetSignalConfig?.(row.path, { radix: r });
          onClose();
        }
      }
    };
    const onResize = () => onClose();
    document.addEventListener("pointerdown", onPointerDown, true);
    document.addEventListener("mousedown", onPointerDown, true);
    document.addEventListener("keydown", onKeyDown, true);
    window.addEventListener("resize", onResize);
    return () => {
      document.removeEventListener("pointerdown", onPointerDown, true);
      document.removeEventListener("mousedown", onPointerDown, true);
      document.removeEventListener("keydown", onKeyDown, true);
      window.removeEventListener("resize", onResize);
    };
  }, [onClose, onSetSignalConfig, row.path]);

  const activeRadix: Radix = cfg.radix ?? globalRadix;
  const activeMode = cfg.displayMode ?? "digital";
  const activeHeight: TraceRowHeight = cfg.rowHeight ?? "normal";

  const content = (
    <div
      ref={menuRef}
      className="wave-portal-menu-root"
      data-testid="wave-trace-context-menu"
      data-portal-menu="true"
      style={{
        position: "fixed",
        left: pos.left,
        top: pos.top,
        zIndex: 10000,
      }}
    >
      <div
        className="trace-context-menu wave-context-menu-surface"
        role="menu"
        aria-label={`Trace options for ${row.path}`}
        data-testid="trace-context-menu"
      >
        <div className="ctx-menu-head mono small ellipsis" title={row.path}>
          {row.path}
        </div>

        {/* Debug & Provenance Actions */}
        <button
          type="button"
          role="menuitem"
          className="menu-item"
          data-testid="ctx-action-cone"
          onClick={() => {
            onRunCone(row.path);
            onClose();
          }}
        >
          <span>Trace Driver Cone</span>
          <span className="muted mono small">Ctrl+D</span>
        </button>
        {onTraceLoads && (
          <button
            type="button"
            role="menuitem"
            className="menu-item"
            data-testid="ctx-action-loads"
            onClick={() => {
              onTraceLoads(row.path);
              onClose();
            }}
          >
            <span>Trace Active Loads</span>
            <span className="muted mono small">L</span>
          </button>
        )}
        <button
          type="button"
          role="menuitem"
          className="menu-item"
          data-testid="ctx-action-xorigin"
          onClick={() => {
            onRunXOrigin(row.path);
            onClose();
          }}
        >
          <span>Find X-Origin</span>
        </button>
        <button
          type="button"
          role="menuitem"
          className="menu-item"
          data-testid="ctx-action-why"
          onClick={() => {
            onWhyValue?.(row.path);
            onClose();
          }}
        >
          <span>Why Value</span>
        </button>
        <button
          type="button"
          role="menuitem"
          className="menu-item"
          data-testid="ctx-action-force"
          onClick={() => {
            onOpenForce?.(row.path);
            onClose();
          }}
        >
          <span>Force / Deposit / Release</span>
        </button>
        <button
          type="button"
          role="menuitem"
          className="menu-item"
          data-testid="ctx-action-source"
          onClick={() => {
            onGoToSource?.(row.path);
            onClose();
          }}
        >
          <span>Go to Source</span>
        </button>

        <div className="menu-sep" role="separator" />

        {/* Radix */}
        <div className="ctx-section">
          <span className="ctx-label muted small">Radix</span>
          <div className="ctx-pill-row">
            {RADIX_OPTIONS.map((r) => (
              <button
                key={r.id}
                type="button"
                role="menuitem"
                className={`ctx-pill mono ${activeRadix === r.id ? "on" : ""}`}
                data-testid={`ctx-radix-${r.id}`}
                onClick={() => {
                  onSetSignalConfig?.(row.path, { radix: r.id });
                  onClose();
                }}
              >
                {r.label}
              </button>
            ))}
          </div>
        </div>

        {/* Display Mode */}
        <div className="ctx-section">
          <span className="ctx-label muted small">Display Mode</span>
          <div className="ctx-pill-row">
            <button
              type="button"
              role="menuitem"
              className={`ctx-pill ${activeMode === "digital" ? "on" : ""}`}
              data-testid="ctx-mode-digital"
              onClick={() => {
                onSetSignalConfig?.(row.path, { displayMode: "digital" });
                onClose();
              }}
            >
              Digital
            </button>
            <button
              type="button"
              role="menuitem"
              className={`ctx-pill ${activeMode === "analog" ? "on" : ""}`}
              data-testid="ctx-mode-analog"
              onClick={() => {
                onSetSignalConfig?.(row.path, { displayMode: "analog" });
                onClose();
              }}
            >
              Analog (Step)
            </button>
            <button
              type="button"
              role="menuitem"
              className={`ctx-pill ${activeMode === "analog_linear" ? "on" : ""}`}
              data-testid="ctx-mode-analog-linear"
              onClick={() => {
                onSetSignalConfig?.(row.path, { displayMode: "analog_linear" });
                onClose();
              }}
            >
              Analog (Linear)
            </button>
          </div>
        </div>

        {/* Protocol / Value Decoder (Sandboxed, Zero-Fork) */}
        <div className="ctx-section">
          <span className="ctx-label muted small">Decoder</span>
          <div className="ctx-pill-row">
            {BUILTIN_DECODERS.map((dec) => (
              <button
                key={dec.id}
                type="button"
                role="menuitem"
                className={`ctx-pill ${(cfg.decoder ?? "none") === dec.id ? "on" : ""}`}
                data-testid={`ctx-decoder-${dec.id}`}
                title={dec.label}
                onClick={() => {
                  onSetSignalConfig?.(row.path, { decoder: dec.id });
                  onClose();
                }}
              >
                {dec.shortLabel}
              </button>
            ))}
          </div>
        </div>

        {/* Row Height */}
        <div className="ctx-section">
          <span className="ctx-label muted small">Row Height</span>
          <div className="ctx-pill-row">
            {HEIGHT_OPTIONS.map((h) => (
              <button
                key={h.id}
                type="button"
                role="menuitem"
                className={`ctx-pill ${activeHeight === h.id ? "on" : ""}`}
                data-testid={`ctx-height-${h.id}`}
                onClick={() => {
                  onSetSignalConfig?.(row.path, { rowHeight: h.id });
                  onClose();
                }}
              >
                {h.label}
              </button>
            ))}
          </div>
        </div>

        {/* Trace Color */}
        <div className="ctx-section">
          <span className="ctx-label muted small">Trace Color</span>
          <div className="ctx-color-row">
            {TRACE_COLOR_PRESETS.map((c) => (
              <button
                key={c.id}
                type="button"
                role="menuitem"
                aria-label={`Color ${c.label}`}
                data-testid={`ctx-color-${c.id}`}
                title={c.label}
                className={`ctx-swatch ${(cfg.color ?? "default") === c.id ? "on" : ""}`}
                style={{ backgroundColor: c.hex ?? "var(--surface-2)" }}
                onClick={() => {
                  onSetSignalConfig?.(row.path, { color: c.id });
                  onClose();
                }}
              />
            ))}
          </div>
        </div>

        <div className="menu-sep" role="separator" />

        {/* Group Assignment */}
        <div className="ctx-section">
          <span className="ctx-label muted small">Add to Group</span>
          <div className="ctx-pill-row">
            <button
              type="button"
              role="menuitem"
              className={`ctx-pill ${!cfg.groupId ? "on" : ""}`}
              data-testid="ctx-group-none"
              onClick={() => {
                onAssignSignalGroup?.(row.path, null);
                onClose();
              }}
            >
              Ungrouped
            </button>
            {traceGroups.map((g) => {
              const chain: string[] = [g.name];
              let curParent = g.parentId ?? null;
              let guard = 0;
              while (curParent && guard < 8) {
                const p = traceGroups.find((x) => x.id === curParent);
                if (!p) break;
                chain.unshift(p.name);
                curParent = p.parentId ?? null;
                guard += 1;
              }
              return (
                <button
                  key={g.id}
                  type="button"
                  role="menuitem"
                  className={`ctx-pill ${cfg.groupId === g.id ? "on" : ""}`}
                  data-testid={`ctx-group-${g.id}`}
                  onClick={() => {
                    onAssignSignalGroup?.(row.path, g.id);
                    onClose();
                  }}
                >
                  {chain.join(" / ")}
                </button>
              );
            })}
            <button
              type="button"
              role="menuitem"
              className="ctx-pill"
              data-testid="ctx-group-new"
              onClick={() => {
                if (onCreateGroup) {
                  const gid = onCreateGroup(`Group ${traceGroups.length + 1}`, row.path);
                  onAssignSignalGroup?.(row.path, gid);
                }
                onClose();
              }}
            >
              + New Group
            </button>
          </div>
        </div>

        {row.width === 1 && onSetRefClock && (
          <button
            type="button"
            role="menuitem"
            className="menu-item"
            data-testid="ctx-action-ref-clock"
            onClick={() => {
              onSetRefClock(isRefClock ? null : row.path);
              onClose();
            }}
          >
            <span>{isRefClock ? "Clear Reference Clock" : "Set as Reference Clock (▲ & Cycles)"}</span>
          </button>
        )}

        {row.width > 1 && (
          <button
            type="button"
            role="menuitem"
            className="menu-item"
            data-testid="ctx-action-expand-bits"
            onClick={() => {
              onToggleExpandBus?.(row.path);
              onClose();
            }}
          >
            <span>{isExpanded ? "Collapse Bits" : "Expand Bits"}</span>
          </button>
        )}

        <div className="menu-sep" role="separator" />

        <button
          type="button"
          role="menuitem"
          className="menu-item ctx-danger"
          data-testid="ctx-action-remove"
          onClick={() => {
            onRemoveSignal(row.path);
            onClose();
          }}
        >
          <span>Remove Trace</span>
          <span className="muted mono small">Del</span>
        </button>
      </div>
    </div>
  );

  if (typeof document === "undefined") return content;
  return createPortal(content, document.body);
}
