// Named, Color-Coded Waveform Markers & Bookmarks CRUD + Serialization Helpers.

import type { TraceColorPreset, WaveMarker } from "../types";
import { snapToTimescale } from "./timescale";

/** Built-in color presets available for named `svWave` timeline markers. */
export const MARKER_COLOR_PALETTE: readonly {
  id: TraceColorPreset;
  label: string;
  hex: string;
}[] = [
  { id: "indigo", label: "Indigo", hex: "#5856D6" },
  { id: "emerald", label: "Emerald", hex: "#16A34A" },
  { id: "amber", label: "Amber", hex: "#D97706" },
  { id: "rose", label: "Rose", hex: "#E11D48" },
  { id: "cyan", label: "Cyan", hex: "#0891B2" },
  { id: "violet", label: "Violet", hex: "#7C3AED" },
];

/** Resolves the CSS hex color for a marker's {@link TraceColorPreset}. */
export function markerHex(color?: TraceColorPreset): string {
  return MARKER_COLOR_PALETTE.find((c) => c.id === color)?.hex ?? "#5856D6";
}

/** Returns a new marker array sorted chronologically by `time`, then `label`. */
export function sortMarkers(markers: readonly WaveMarker[]): WaveMarker[] {
  return [...markers].sort((a, b) => {
    if (a.time !== b.time) return a.time - b.time;
    return a.label.localeCompare(b.label);
  });
}

let markerSeq = 0;

/** Creates a timescale-snapped marker and returns it with the updated sorted marker list. */
export function createMarker(
  existing: readonly WaveMarker[],
  rawTime: number,
  precisionStep: number,
  minT: number,
  maxT: number,
  label?: string,
  color?: TraceColorPreset,
): { marker: WaveMarker; markers: WaveMarker[] } {
  const snapped = snapToTimescale(rawTime, precisionStep, minT, maxT);
  const idx = existing.length + 1;
  markerSeq += 1;
  const chosenColor =
    color ?? MARKER_COLOR_PALETTE[(idx - 1) % MARKER_COLOR_PALETTE.length].id;
  const trimmedLabel = label?.trim();
  const marker: WaveMarker = {
    id: `m-${Date.now()}-${markerSeq}`,
    label: trimmedLabel && trimmedLabel.length > 0 ? trimmedLabel : `M${idx}`,
    time: snapped,
    color: chosenColor,
  };
  return { marker, markers: sortMarkers([...existing, marker]) };
}

/** Renames an existing marker by ID and re-sorts the marker list. */
export function renameMarker(
  markers: readonly WaveMarker[],
  id: string,
  newLabel: string,
): WaveMarker[] {
  const trimmed = newLabel.trim();
  if (!trimmed) return [...markers];
  return sortMarkers(
    markers.map((m) => (m.id === id ? { ...m, label: trimmed } : m)),
  );
}

/** Updates the color preset of an existing marker by ID. */
export function recolorMarker(
  markers: readonly WaveMarker[],
  id: string,
  color: TraceColorPreset,
): WaveMarker[] {
  return markers.map((m) => (m.id === id ? { ...m, color } : m));
}

/** Removes a marker by ID from the marker list. */
export function deleteMarker(
  markers: readonly WaveMarker[],
  id: string,
): WaveMarker[] {
  return markers.filter((m) => m.id !== id);
}

/** Validates and precision-quantizes markers loaded from `.svppw` layout JSON. */
export function normalizeMarkers(
  raw: unknown,
  precisionStep: number,
  maxT: number,
): WaveMarker[] {
  if (!Array.isArray(raw)) return [];
  const validColors = new Set<TraceColorPreset>(
    MARKER_COLOR_PALETTE.map((c) => c.id),
  );
  const out: WaveMarker[] = [];
  for (let i = 0; i < raw.length; i++) {
    const item = raw[i] as Partial<WaveMarker> | null;
    if (!item || typeof item.time !== "number" || !Number.isFinite(item.time)) {
      continue;
    }
    const id =
      typeof item.id === "string" && item.id.trim().length > 0
        ? item.id.trim()
        : `m-loaded-${i + 1}`;
    const label =
      typeof item.label === "string" && item.label.trim().length > 0
        ? item.label.trim()
        : `M${i + 1}`;
    const color: TraceColorPreset =
      item.color && validColors.has(item.color)
        ? item.color
        : MARKER_COLOR_PALETTE[i % MARKER_COLOR_PALETTE.length].id;
    out.push({
      id,
      label,
      time: snapToTimescale(item.time, precisionStep, 0, Math.max(maxT, item.time)),
      color,
      note: typeof item.note === "string" ? item.note : undefined,
    });
  }
  return sortMarkers(out);
}
