// Clickable Time-Ruler Marker Flags + Compact Named Markers Popover/Strip.

import { useState } from "react";
import type { TraceColorPreset, WaveMarker } from "../types";
import { MARKER_COLOR_PALETTE, markerHex } from "./markers";
import { formatTimeWithUnit, type TimescaleMeta } from "./timescale";

/** Renders clickable named marker flags along the `svWave` time ruler. */
export function MarkerRulerFlags({
  markers,
  tStart,
  tEnd,
  canvasW,
  timescale,
  onJumpToMarker,
}: {
  markers: readonly WaveMarker[];
  tStart: number;
  tEnd: number;
  canvasW: number;
  timescale: TimescaleMeta;
  onJumpToMarker: (marker: WaveMarker) => void;
}) {
  const span = Math.max(1, tEnd - tStart);
  const visible = markers.filter((m) => m.time >= tStart && m.time <= tEnd);
  if (visible.length === 0) return null;

  return (
    <div className="wave-marker-flags-layer" aria-label="Waveform marker flags">
      {visible.map((m) => {
        const leftPx = Math.max(2, Math.min(canvasW - 28, ((m.time - tStart) / span) * canvasW));
        const col = markerHex(m.color);
        return (
          <button
            key={m.id}
            type="button"
            className="wave-marker-flag mono"
            data-testid="wave-marker-flag"
            data-marker-id={m.id}
            data-marker-time={String(m.time)}
            style={{
              left: `${leftPx}px`,
              backgroundColor: col,
            }}
            title={`Jump C1 to marker ${m.label} (${formatTimeWithUnit(m.time, timescale)})`}
            onClick={(e) => {
              e.stopPropagation();
              onJumpToMarker(m);
            }}
          >
            {m.label}
          </button>
        );
      })}
    </div>
  );
}

/** Collapsible panel for adding, renaming, recoloring, jumping to, and deleting markers. */
export function MarkersPanel({
  markers,
  c1,
  timescale,
  onJumpToMarker,
  onAddMarkerAtC1,
  onRenameMarker,
  onRecolorMarker,
  onDeleteMarker,
  onClose,
}: {
  markers: readonly WaveMarker[];
  c1: number | null;
  timescale: TimescaleMeta;
  onJumpToMarker: (marker: WaveMarker) => void;
  onAddMarkerAtC1: () => void;
  onRenameMarker: (id: string, label: string) => void;
  onRecolorMarker: (id: string, color: TraceColorPreset) => void;
  onDeleteMarker: (id: string) => void;
  onClose: () => void;
}) {
  const [editingId, setEditingId] = useState<string | null>(null);
  const [draft, setDraft] = useState("");

  const commitRename = (id: string) => {
    if (draft.trim()) {
      onRenameMarker(id, draft.trim());
    }
    setEditingId(null);
  };

  return (
    <div
      className="wave-markers-panel"
      data-testid="wave-markers-panel"
      role="region"
      aria-label="Named waveform markers"
    >
      <div className="wave-markers-head">
        <span className="strong small">Markers ({markers.length})</span>
        <span className="spacer" />
        <button
          type="button"
          className="wave-mini-btn"
          data-testid="wave-markers-panel-add"
          onClick={onAddMarkerAtC1}
        >
          + At C1
        </button>
        <button
          type="button"
          className="wave-mini-btn"
          aria-label="Close markers panel"
          onClick={onClose}
        >
          ×
        </button>
      </div>

      {markers.length === 0 ? (
        <div className="wave-markers-empty muted small">
          No markers yet. Press <kbd>M</kbd>, click <strong>+ Marker</strong>, or double-click the ruler.
        </div>
      ) : (
        <div className="wave-markers-list">
          {markers.map((m) => {
            const dt = c1 !== null ? m.time - c1 : null;
            const dtStr =
              dt === null
                ? "—"
                : dt === 0
                  ? "0"
                  : `${dt > 0 ? "+" : "-"}${formatTimeWithUnit(Math.abs(dt), timescale)}`;
            const isEditing = editingId === m.id;
            return (
              <div
                key={m.id}
                className="wave-marker-row"
                data-testid={`wave-marker-item-${m.id}`}
                data-marker-time={String(m.time)}
              >
                <button
                  type="button"
                  className="wave-marker-dot"
                  style={{ backgroundColor: markerHex(m.color) }}
                  title="Cycle marker color"
                  aria-label={`Cycle color for marker ${m.label}`}
                  onClick={() => {
                    const idx = MARKER_COLOR_PALETTE.findIndex((c) => c.id === m.color);
                    const next =
                      MARKER_COLOR_PALETTE[(idx + 1) % MARKER_COLOR_PALETTE.length].id;
                    onRecolorMarker(m.id, next);
                  }}
                />
                {isEditing ? (
                  <input
                    className="wave-marker-rename-input mono small"
                    aria-label="Rename marker"
                    autoFocus
                    value={draft}
                    onChange={(e) => setDraft(e.target.value)}
                    onBlur={() => commitRename(m.id)}
                    onKeyDown={(e) => {
                      if (e.key === "Enter") {
                        e.preventDefault();
                        commitRename(m.id);
                      } else if (e.key === "Escape") {
                        e.preventDefault();
                        setEditingId(null);
                      }
                    }}
                  />
                ) : (
                  <button
                    type="button"
                    className="wave-marker-jump mono small ellipsis"
                    onClick={() => onJumpToMarker(m)}
                    title={`Jump C1 to ${formatTimeWithUnit(m.time, timescale)}`}
                  >
                    <span className="strong">{m.label}</span>
                    <span className="muted">{formatTimeWithUnit(m.time, timescale)}</span>
                    <span className="wave-marker-dt muted">ΔC1 {dtStr}</span>
                  </button>
                )}
                <button
                  type="button"
                  className="wave-mini-btn"
                  aria-label={`Rename marker ${m.label}`}
                  title="Rename marker"
                  onClick={() => {
                    setEditingId(m.id);
                    setDraft(m.label);
                  }}
                >
                  ✎
                </button>
                <button
                  type="button"
                  className="wave-mini-btn wave-danger-btn"
                  aria-label={`Delete marker ${m.label}`}
                  title="Delete marker"
                  onClick={() => onDeleteMarker(m.id)}
                >
                  ×
                </button>
              </div>
            );
          })}
        </div>
      )}
    </div>
  );
}
