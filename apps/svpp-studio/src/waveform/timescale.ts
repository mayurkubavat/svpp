// Strict SV Timescale Precision Quantization, Unit Formatting & Magnetic Edge Snapping.

import type { SignalTraceRow, TimescaleFields } from "../types";

/** Resolved IEEE 1800 timescale unit, precision, step, and display metadata. */
export interface TimescaleMeta {
  timeunit_exp: number;
  timeprecision_exp: number;
  time_precision_step: number;
  time_unit_label: string;
  timescale_str: string;
}

/** Default fallback timescale (`1ns / 1ns`) used when a trace omits timescale metadata. */
export const DEFAULT_TIMESCALE: TimescaleMeta = {
  timeunit_exp: -9,
  timeprecision_exp: -9,
  time_precision_step: 1,
  time_unit_label: "ns",
  timescale_str: "1ns / 1ns",
};

/** Maps a base-10 timescale exponent (e.g. `-9`) to its SI unit label (`"ns"`, `"ps"`, `"fs"`). */
export function unitLabelForExp(exp: number): string {
  if (!Number.isFinite(exp) || exp > 0 || exp < -15) return "ticks";
  if (exp === 0) return "s";
  if (exp >= -3) return "ms";
  if (exp >= -6) return "us";
  if (exp >= -9) return "ns";
  if (exp >= -12) return "ps";
  return "fs";
}

/** Formats a base-10 timescale exponent into an IEEE 1800 literal such as `"100ps"` or `"1ns"`. */
export function formatExpPart(exp: number): string {
  switch (exp) {
    case 0:
      return "1s";
    case -1:
      return "100ms";
    case -2:
      return "10ms";
    case -3:
      return "1ms";
    case -4:
      return "100us";
    case -5:
      return "10us";
    case -6:
      return "1us";
    case -7:
      return "100ns";
    case -8:
      return "10ns";
    case -9:
      return "1ns";
    case -10:
      return "100ps";
    case -11:
      return "10ps";
    case -12:
      return "1ps";
    case -13:
      return "100fs";
    case -14:
      return "10fs";
    case -15:
      return "1fs";
    default:
      return "";
  }
}

/** Resolves effective timescale metadata from waveform / workspace payloads. */
export function resolveTimescale(
  waveform?: TimescaleFields | null,
  workspace?: TimescaleFields | null,
): TimescaleMeta {
  const unitExp =
    typeof waveform?.timeunit_exp === "number"
      ? waveform.timeunit_exp
      : typeof workspace?.timeunit_exp === "number"
        ? workspace.timeunit_exp
        : DEFAULT_TIMESCALE.timeunit_exp;

  const precExp =
    typeof waveform?.timeprecision_exp === "number"
      ? waveform.timeprecision_exp
      : typeof workspace?.timeprecision_exp === "number"
        ? workspace.timeprecision_exp
        : DEFAULT_TIMESCALE.timeprecision_exp;

  const rawStep =
    waveform?.time_precision_step ??
    workspace?.time_precision_step ??
    DEFAULT_TIMESCALE.time_precision_step;
  const step = Number.isFinite(rawStep) && rawStep >= 1 ? Math.max(1, Math.round(rawStep)) : 1;

  const label =
    waveform?.time_unit_label ??
    workspace?.time_unit_label ??
    unitLabelForExp(precExp);

  const unitPart = formatExpPart(unitExp);
  const precPart = formatExpPart(precExp);
  const tsStr =
    waveform?.timescale_str ??
    workspace?.timescale_str ??
    (unitPart && precPart ? `${unitPart} / ${precPart}` : "1 tick");

  return {
    timeunit_exp: unitExp,
    timeprecision_exp: precExp,
    time_precision_step: step,
    time_unit_label: label,
    timescale_str: tsStr,
  };
}

/**
 * Strictly quantizes `rawTime` to an exact integer multiple of `precisionStep` (>= 1),
 * clamped within `[minT, maxT]`. Never returns fractional sub-precision floats.
 */
export function snapToTimescale(
  rawTime: number,
  precisionStep: number,
  minT: number,
  maxT: number,
): number {
  const step = Number.isFinite(precisionStep) && precisionStep >= 1
    ? Math.max(1, Math.round(precisionStep))
    : 1;
  const loRaw = Number.isFinite(minT) ? minT : 0;
  const hiRaw = Number.isFinite(maxT) ? Math.max(loRaw, maxT) : loRaw;

  const lo = Math.ceil(loRaw / step) * step;
  const hi = Math.floor(hiRaw / step) * step;
  const clampedRaw = Number.isFinite(rawTime) ? rawTime : loRaw;
  const snapped = Math.round(clampedRaw / step) * step;

  if (lo <= hi) {
    return Math.max(lo, Math.min(hi, snapped));
  }
  // If [minT, maxT] is narrower than one step, fall back to nearest integer within bounds.
  const intLo = Math.round(loRaw);
  const intHi = Math.max(intLo, Math.round(hiRaw));
  return Math.max(intLo, Math.min(intHi, Math.round(clampedRaw)));
}

/** Computes a human-readable tick spacing guaranteed to be an integer multiple of `precisionStep`. */
export function niceTimescaleTickStep(
  span: number,
  widthPx: number,
  precisionStep = 1,
): number {
  const step = Math.max(1, Math.round(precisionStep));
  const approxCount = Math.max(3, Math.floor(widthPx / 92));
  const raw = Math.max(step, span / approxCount);
  const pow = Math.pow(10, Math.floor(Math.log10(Math.max(1, raw))));
  const frac = raw / pow;
  const mult = frac <= 1 ? 1 : frac <= 2 ? 2 : frac <= 5 ? 5 : 10;
  const nice = Math.max(step, Math.round(mult * pow));
  return Math.max(step, Math.ceil(nice / step) * step);
}

/** Returns the base-10 exponent (`0`, `-3`, `-6`, `-9`, `-12`, `-15`) for an SI time unit label. */
export function baseExpForUnitLabel(label: string): number | null {
  switch (label) {
    case "s":
      return 0;
    case "ms":
      return -3;
    case "us":
      return -6;
    case "ns":
      return -9;
    case "ps":
      return -12;
    case "fs":
      return -15;
    default:
      return null;
  }
}

/**
 * Multiplier converting raw integer simulation ticks (each `10^timeprecision_exp` s)
 * into `time_unit_label` units (1 for 1ns/1ps, 10 for 10ns/10ps, 100 for 100ns/100ps).
 */
export function tickScaleForTimescale(ts: TimescaleMeta): number {
  const unit = ts.time_unit_label || "ticks";
  if (unit === "ticks" || ts.timeprecision_exp > 0 || ts.timeprecision_exp < -15) {
    return 1;
  }
  const baseExp = baseExpForUnitLabel(unit);
  if (baseExp === null) return 1;
  const diff = ts.timeprecision_exp - baseExp;
  if (diff < 0 || diff > 2) return 1;
  return Math.pow(10, diff);
}

/** Formats an integer simulation timestamp using real SV timescale units. */
export function formatTimeWithUnit(time: number, ts: TimescaleMeta): string {
  const t = Math.round(time);
  const unit = ts.time_unit_label || "ticks";
  if (unit === "ticks") return `${t}t`;
  const scaled = t * tickScaleForTimescale(ts);
  return `${scaled}${unit}`;
}

/** Formats signed/unsigned delta time and derived frequency `1 / Δt` when physical units apply. */
export function formatDeltaAndFreq(
  dtTicks: number,
  ts: TimescaleMeta,
): { deltaText: string; freqText: string | null } {
  const absDt = Math.abs(Math.round(dtTicks));
  const deltaText = formatTimeWithUnit(absDt, ts);
  if (absDt <= 0 || ts.time_unit_label === "ticks" || ts.timeprecision_exp > 0 || ts.timeprecision_exp < -15) {
    return { deltaText, freqText: null };
  }
  const seconds = absDt * Math.pow(10, ts.timeprecision_exp);
  if (!Number.isFinite(seconds) || seconds <= 0) {
    return { deltaText, freqText: null };
  }
  const hz = 1 / seconds;
  if (hz >= 1e12) return { deltaText, freqText: `${(hz / 1e12).toFixed(2)} THz` };
  if (hz >= 1e9) return { deltaText, freqText: `${(hz / 1e9).toFixed(2)} GHz` };
  if (hz >= 1e6) return { deltaText, freqText: `${(hz / 1e6).toFixed(2)} MHz` };
  if (hz >= 1e3) return { deltaText, freqText: `${(hz / 1e3).toFixed(2)} kHz` };
  return { deltaText, freqText: `${hz.toFixed(2)} Hz` };
}

/**
 * Magnetically snaps `pointerX` to the nearest transition edge on `row` when within
 * `thresholdPx` pixels (default 8px); otherwise snaps strictly to `precisionStep`.
 */
export function findMagneticEdgeTime(
  pointerX: number,
  row: SignalTraceRow | null,
  tStart: number,
  tEnd: number,
  canvasW: number,
  precisionStep: number,
  minT: number,
  maxT: number,
  thresholdPx = 8,
): { time: number; snappedToEdge: boolean; edgeX: number | null } {
  const span = Math.max(1, tEnd - tStart);
  const w = Math.max(1, canvasW);
  const clampedX = Math.max(0, Math.min(w, pointerX));
  const rawTime = tStart + (clampedX / w) * span;
  const fallbackTime = snapToTimescale(rawTime, precisionStep, minT, maxT);

  if (!row || row.segments.length === 0) {
    return { time: fallbackTime, snappedToEdge: false, edgeX: null };
  }

  let bestEdge: number | null = null;
  let bestDist = thresholdPx + 0.001;
  let bestEdgeX: number | null = null;

  const checkEdge = (t: number) => {
    if (t < tStart || t > tEnd) return;
    const ex = ((t - tStart) / span) * w;
    const dist = Math.abs(ex - clampedX);
    if (dist < bestDist) {
      bestDist = dist;
      bestEdge = t;
      bestEdgeX = ex;
    }
  };

  for (const seg of row.segments) {
    checkEdge(seg.t_start);
    checkEdge(seg.t_end);
  }

  if (bestEdge !== null) {
    return {
      time: snapToTimescale(bestEdge, precisionStep, minT, maxT),
      snappedToEdge: true,
      edgeX: bestEdgeX,
    };
  }

  return { time: fallbackTime, snappedToEdge: false, edgeX: null };
}
