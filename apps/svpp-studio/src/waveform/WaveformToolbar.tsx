// Compact svWave Waveform Toolbar:
// Zoom History ([ / ]), Fit (F), Snap-to-Edge, Named Markers, Delta-Cycle Inspector Popover,
// Value / Edge / X-Z Search Bar, and Live C1/C2/Δt/Freq + SV Timescale Readout.

import { useEffect, useLayoutEffect, useRef, useState } from "react";
import { createPortal } from "react-dom";
import type { DeltaCycleEntry, WaveRelationStyle } from "../types";
import {
  formatDeltaAndFreq,
  formatTimeWithUnit,
  type TimescaleMeta,
} from "./timescale";
import type { WaveSearchMode } from "./waveSearch";

/** Props for {@link WaveformToolbar}. */
export interface WaveformToolbarProps {
  timescale: TimescaleMeta;
  c1: number | null;
  c2: number | null;
  selectedSignal: string | null;
  selectedSignalHasX?: boolean;
  canZoomBack: boolean;
  canZoomFwd: boolean;
  snapToEdge: boolean;
  markerCount: number;
  markersPanelOpen: boolean;
  deltaCycles: readonly DeltaCycleEntry[];
  deltaPopoverOpen: boolean;
  deltaLoading: boolean;
  searchMode: WaveSearchMode;
  searchQuery: string;
  searchStatus: string | null;
  arrowMode?: boolean;
  arrowStyle?: WaveRelationStyle;
  relationCount?: number;
  showCausalArrows?: boolean;
  foldCount?: number;
  refClockLabel?: string | null;
  onZoomBack: () => void;
  onZoomFwd: () => void;
  onZoomFit: () => void;
  onToggleSnapToEdge: () => void;
  onAddMarker: () => void;
  onToggleMarkersPanel: () => void;
  onToggleDeltaPopover: () => void;
  onCloseDeltaPopover: () => void;
  onToggleArrowMode?: () => void;
  onArrowStyleChange?: (style: WaveRelationStyle) => void;
  onClearRelations?: () => void;
  onToggleCausalArrows?: () => void;
  onFoldCursors?: () => void;
  onClearFolds?: () => void;
  onClearRefClock?: () => void;
  onJumpSourceLoc?: (loc: string) => void;
  onSearchModeChange: (mode: WaveSearchMode) => void;
  onSearchQueryChange: (q: string) => void;
  onSearchStep: (dir: "prev" | "next") => void;
  onTraceDrivers?: () => void;
  onTraceXOrigin?: () => void;
}

/**
 * Compact `svWave` toolbar providing zoom history, edge-snap toggle, marker
 * controls, delta-cycle inspector, timing diagram controls, and value/edge search.
 */
export function WaveformToolbar({
  timescale,
  c1,
  c2,
  selectedSignal,
  selectedSignalHasX = false,
  canZoomBack,
  canZoomFwd,
  snapToEdge,
  markerCount,
  markersPanelOpen,
  deltaCycles,
  deltaPopoverOpen,
  deltaLoading,
  searchMode,
  searchQuery,
  searchStatus,
  arrowMode = false,
  arrowStyle = "spline",
  relationCount = 0,
  showCausalArrows = true,
  foldCount = 0,
  refClockLabel = null,
  onZoomBack,
  onZoomFwd,
  onZoomFit,
  onToggleSnapToEdge,
  onAddMarker,
  onToggleMarkersPanel,
  onToggleDeltaPopover,
  onCloseDeltaPopover,
  onToggleArrowMode,
  onArrowStyleChange,
  onClearRelations,
  onToggleCausalArrows,
  onFoldCursors,
  onClearFolds,
  onClearRefClock,
  onJumpSourceLoc,
  onSearchModeChange,
  onSearchQueryChange,
  onSearchStep,
  onTraceDrivers,
  onTraceXOrigin,
}: WaveformToolbarProps) {
  const deltaBtnRef = useRef<HTMLButtonElement>(null);
  const deltaPopRef = useRef<HTMLDivElement>(null);
  const [deltaPos, setDeltaPos] = useState<{ left: number; top: number }>({ left: 16, top: 80 });

  useLayoutEffect(() => {
    if (!deltaPopoverOpen) return;
    const btnRect = deltaBtnRef.current?.getBoundingClientRect();
    const vw = typeof window !== "undefined" ? window.innerWidth : 1280;
    const vh = typeof window !== "undefined" ? window.innerHeight : 800;
    const popW = 360;
    const popH = 260;
    const rawLeft = btnRect ? btnRect.left : 16;
    const rawTop = btnRect ? btnRect.bottom + 4 : 80;
    setDeltaPos({
      left: Math.max(8, Math.min(rawLeft, Math.max(8, vw - popW - 8))),
      top: Math.max(8, Math.min(rawTop, Math.max(8, vh - popH - 8))),
    });
  }, [deltaPopoverOpen]);

  useEffect(() => {
    if (!deltaPopoverOpen) return;
    const onDown = (e: Event) => {
      const target = e.target instanceof Node ? e.target : null;
      if (
        target &&
        (deltaPopRef.current?.contains(target) || deltaBtnRef.current?.contains(target))
      ) {
        return;
      }
      onCloseDeltaPopover();
    };
    const onKey = (e: KeyboardEvent) => {
      if (e.key === "Escape") onCloseDeltaPopover();
    };
    document.addEventListener("pointerdown", onDown, true);
    document.addEventListener("mousedown", onDown, true);
    document.addEventListener("keydown", onKey);
    return () => {
      document.removeEventListener("pointerdown", onDown, true);
      document.removeEventListener("mousedown", onDown, true);
      document.removeEventListener("keydown", onKey);
    };
  }, [deltaPopoverOpen, onCloseDeltaPopover]);

  const dtInfo =
    c1 !== null && c2 !== null ? formatDeltaAndFreq(Math.abs(c2 - c1), timescale) : null;
  const needsValueInput = searchMode === "eq" || searchMode === "neq";
  const selectedShort = selectedSignal ? selectedSignal.split(".").pop() ?? selectedSignal : null;

  const deltaPopoverNode =
    deltaPopoverOpen && typeof document !== "undefined"
      ? createPortal(
          <div
            ref={deltaPopRef}
            className="wave-delta-popover"
            data-testid="wave-delta-popover"
            role="dialog"
            aria-label="Delta-cycle transitions at C1"
            style={{
              position: "fixed",
              left: deltaPos.left,
              top: deltaPos.top,
              zIndex: 10000,
            }}
          >
            <div className="wave-delta-head">
              <span className="strong small mono">
                Δ-Cycles @ {c1 !== null ? formatTimeWithUnit(c1, timescale) : "—"}
              </span>
              <span className="muted small mono">({deltaCycles.length} events)</span>
              <span className="spacer" />
              <button
                type="button"
                className="wave-mini-btn"
                aria-label="Close delta-cycle popover"
                onClick={onCloseDeltaPopover}
              >
                ×
              </button>
            </div>
            {deltaLoading ? (
              <div className="wave-delta-empty muted small">Querying delta-cycle events…</div>
            ) : deltaCycles.length === 0 ? (
              <div className="wave-delta-empty muted small">
                No zero-time transitions recorded exactly at{" "}
                {c1 !== null ? formatTimeWithUnit(c1, timescale) : "C1"}. Click a transition edge to
                inspect delta ordering.
              </div>
            ) : (
              <div className="wave-delta-list">
                {deltaCycles.map((ev, idx) => (
                  <div
                    key={`${ev.path}-${ev.delta}-${idx}`}
                    className="wave-delta-row mono small"
                    data-testid="wave-delta-entry"
                  >
                    <span className="wave-delta-badge">Δ{ev.delta}</span>
                    <span className="wave-delta-path ellipsis" title={ev.path}>
                      {ev.path}
                    </span>
                    <span
                      className={`wave-delta-val ${ev.has_x ? "val-x" : ev.has_z ? "val-z" : ""}`}
                    >
                      {ev.value}
                      {ev.forced ? " (F)" : ""}
                    </span>
                    {ev.source_loc && onJumpSourceLoc && (
                      <button
                        type="button"
                        className="wave-mini-btn"
                        title={`Jump to ${ev.source_loc}`}
                        onClick={() => {
                          onJumpSourceLoc(ev.source_loc!);
                          onCloseDeltaPopover();
                        }}
                      >
                        src
                      </button>
                    )}
                  </div>
                ))}
              </div>
            )}
          </div>,
          document.body,
        )
      : null;

  return (
    <div className="wave-toolbar" data-testid="wave-toolbar" role="toolbar" aria-label="Waveform controls">
      {/* Zoom History & Fit */}
      <div className="wave-tb-group" role="group" aria-label="Zoom history">
        <button
          type="button"
          className="wave-tb-btn mono"
          data-testid="wave-zoom-back"
          disabled={!canZoomBack}
          title="Zoom Back ([)"
          aria-label="Zoom Back"
          onClick={onZoomBack}
        >
          [
        </button>
        <button
          type="button"
          className="wave-tb-btn mono"
          data-testid="wave-zoom-fwd"
          disabled={!canZoomFwd}
          title="Zoom Forward (])"
          aria-label="Zoom Forward"
          onClick={onZoomFwd}
        >
          ]
        </button>
        <button
          type="button"
          className="wave-tb-btn"
          data-testid="wave-zoom-fit"
          title="Zoom Full (F or right-to-left drag)"
          aria-label="Zoom Full"
          onClick={onZoomFit}
        >
          Fit
        </button>
      </div>

      {/* Snap-to-Edge + Named Markers + Delta Cycles */}
      <div className="wave-tb-group" role="group" aria-label="Snapping, markers, and delta cycles">
        <button
          type="button"
          className={`wave-tb-btn ${snapToEdge ? "active" : ""}`}
          data-testid="wave-snap-edge-toggle"
          aria-pressed={snapToEdge}
          title="Toggle magnetic Snap-to-Edge within 8px of hovered signal transitions"
          onClick={onToggleSnapToEdge}
        >
          Snap
        </button>
        <button
          type="button"
          className="wave-tb-btn"
          data-testid="wave-add-marker"
          title="Drop named marker at C1 (M)"
          onClick={onAddMarker}
        >
          +Mark
        </button>
        <button
          type="button"
          className={`wave-tb-btn ${markersPanelOpen ? "active" : ""}`}
          data-testid="wave-markers-toggle"
          aria-pressed={markersPanelOpen}
          title="Toggle named markers list"
          onClick={onToggleMarkersPanel}
        >
          Markers{markerCount > 0 ? ` (${markerCount})` : ""}
        </button>
        <button
          ref={deltaBtnRef}
          type="button"
          className={`wave-tb-btn mono ${deltaPopoverOpen ? "active" : ""}`}
          data-testid="wave-delta-btn"
          aria-expanded={deltaPopoverOpen}
          title="Inspect same-timestamp delta-cycle transition sequence at C1"
          onClick={onToggleDeltaPopover}
        >
          Δ ({deltaCycles.length})
        </button>
      </div>

      {/* Timing Diagram Controls: Relation Arrows, Auto-Causal, Dead-Zone Folds, Ref Clock */}
      <div className="wave-tb-group" role="group" aria-label="Diagram relations and folding">
        {onToggleArrowMode && (
          <button
            type="button"
            className={`wave-tb-btn ${arrowMode ? "active" : ""}`}
            data-testid="wave-arrow-mode-btn"
            aria-pressed={arrowMode}
            title="Draw signal-to-signal relation arrow (A): click source edge, then target edge"
            onClick={onToggleArrowMode}
          >
            ↗ Arrow{relationCount > 0 ? ` (${relationCount})` : ""}
          </button>
        )}
        {arrowMode && onArrowStyleChange && (
          <select
            className="wave-search-select mono"
            data-testid="wave-arrow-style-select"
            aria-label="Relation arrow style"
            value={arrowStyle}
            onChange={(e) => onArrowStyleChange(e.target.value as WaveRelationStyle)}
          >
            <option value="spline">~&gt; Spline</option>
            <option value="ortho">-|&gt; Ortho</option>
            <option value="straight">-&gt; Straight</option>
            <option value="span">&lt;-&gt; Span</option>
          </select>
        )}
        {relationCount > 0 && onClearRelations && (
          <button
            type="button"
            className="wave-tb-btn"
            data-testid="wave-clear-relations-btn"
            title="Clear manual relation arrows"
            onClick={onClearRelations}
          >
            ×↗
          </button>
        )}
        {onToggleCausalArrows && (
          <button
            type="button"
            className={`wave-tb-btn ${showCausalArrows ? "active" : ""}`}
            data-testid="wave-causal-arrows-btn"
            aria-pressed={showCausalArrows}
            title="Auto-draw causal arrows from Driver Cone, X-Origin & Active Loads"
            onClick={onToggleCausalArrows}
          >
            Causal
          </button>
        )}
        {onFoldCursors && (
          <button
            type="button"
            className="wave-tb-btn"
            data-testid="wave-fold-range-btn"
            disabled={c1 === null || c2 === null || c1 === c2}
            title="Fold idle dead-zone between C1 and C2 into a ≈ break glyph"
            onClick={onFoldCursors}
          >
            ≈ Fold
          </button>
        )}
        {foldCount > 0 && onClearFolds && (
          <button
            type="button"
            className="wave-tb-btn active"
            data-testid="wave-unfold-all-btn"
            title="Unfold all collapsed dead-zone intervals"
            onClick={onClearFolds}
          >
            Unfold ({foldCount})
          </button>
        )}
        {refClockLabel && onClearRefClock && (
          <button
            type="button"
            className="wave-tb-btn active mono"
            data-testid="wave-ref-clock-pill"
            title={`Reference clock: ${refClockLabel} (click to clear)`}
            onClick={onClearRefClock}
          >
            ▲ {refClockLabel.split(".").pop()}
          </button>
        )}
      </div>

      {/* One-Click Driver & X-Origin Trace for Selected Signal */}
      {(onTraceDrivers || onTraceXOrigin) && (
        <div className="wave-tb-group" role="group" aria-label="Signal driver tracing">
          {onTraceDrivers && (
            <button
              type="button"
              className="wave-tb-btn wave-tb-driver"
              data-testid="wave-trace-drivers-btn"
              disabled={!selectedSignal}
              title={
                selectedSignal
                  ? `Trace drivers of ${selectedSignal} at C1 (or double-click signal/wave)`
                  : "Select a signal to trace its RTL drivers"
              }
              onClick={onTraceDrivers}
            >
              <svg width="11" height="11" viewBox="0 0 12 12" aria-hidden="true" fill="none" stroke="currentColor" strokeWidth="1.4" strokeLinecap="round" strokeLinejoin="round" style={{ marginRight: 3 }}>
                <circle cx="2.5" cy="3" r="1.4" />
                <circle cx="2.5" cy="9" r="1.4" />
                <circle cx="9.5" cy="6" r="1.5" />
                <path d="M3.9 3.4L8 5.6M3.9 8.6L8 6.4" />
              </svg>
              Drivers
            </button>
          )}
          {onTraceXOrigin && selectedSignal && selectedSignalHasX && (
            <button
              type="button"
              className="wave-tb-btn wave-tb-xorigin mono"
              data-testid="wave-trace-xorigin-btn"
              title={`Trace X-origin of ${selectedSignal} at C1`}
              onClick={onTraceXOrigin}
            >
              X-Origin
            </button>
          )}
        </div>
      )}

      {/* Value / Edge / X-Z Search Bar */}
      <div
        className="wave-search-bar"
        data-testid="wave-search-bar"
        role="search"
        aria-label="Waveform value and edge search"
      >
        <select
          className="wave-search-select mono"
          data-testid="wave-search-mode"
          aria-label="Search condition"
          value={searchMode}
          onChange={(e) => onSearchModeChange(e.target.value as WaveSearchMode)}
        >
          <option value="eq">== val</option>
          <option value="neq">!= val</option>
          <option value="rising">Rising ↑</option>
          <option value="falling">Falling ↓</option>
          <option value="any_edge">Any Edge</option>
          <option value="xz">X / Z</option>
        </select>
        <input
          type="text"
          className="wave-search-input mono"
          data-testid="wave-search-input"
          aria-label="Search value"
          placeholder={
            needsValueInput
              ? selectedShort
                ? `${selectedShort} val…`
                : "val (8'hxx)"
              : selectedShort
                ? `${selectedShort} (${searchMode})`
                : searchMode
          }
          disabled={!needsValueInput}
          value={searchQuery}
          onChange={(e) => onSearchQueryChange(e.target.value)}
          onKeyDown={(e) => {
            if (e.key === "Enter") {
              e.preventDefault();
              onSearchStep(e.shiftKey ? "prev" : "next");
            }
          }}
        />
        <button
          type="button"
          className="wave-tb-btn"
          data-testid="wave-search-prev"
          title="Find previous match"
          aria-label="Search previous"
          onClick={() => onSearchStep("prev")}
        >
          ◀
        </button>
        <button
          type="button"
          className="wave-tb-btn"
          data-testid="wave-search-next"
          title="Find next match"
          aria-label="Search next"
          onClick={() => onSearchStep("next")}
        >
          ▶
        </button>
        {searchStatus && (
          <span className="wave-search-status mono" data-testid="wave-search-status">
            {searchStatus}
          </span>
        )}
      </div>

      <span className="spacer" />

      {/* Live Cursor Readout + SV Timescale Pill */}
      <div className="wave-readout-cluster mono">
        <span className="wave-cursor-readout" data-testid="wave-cursor-readout">
          C1={c1 !== null ? formatTimeWithUnit(c1, timescale) : "—"}
          {c2 !== null && dtInfo ? (
            <>
              {" · "}C2={formatTimeWithUnit(c2, timescale)}
              {" · "}Δt={dtInfo.deltaText}
              {dtInfo.freqText ? ` (${dtInfo.freqText})` : ""}
            </>
          ) : null}
        </span>
        <span
          className="wave-timescale-pill"
          data-testid="wave-timescale-pill"
          title={`SV Timescale: ${timescale.timescale_str} (step=${timescale.time_precision_step} ${timescale.time_unit_label})`}
        >
          {timescale.timescale_str}
        </span>
      </div>

      {deltaPopoverNode}
    </div>
  );
}
