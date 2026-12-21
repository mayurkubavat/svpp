// Signal Value, Edge (Rising/Falling/Any), and X/Z Forward/Backward Waveform Search
// plus Tab / Shift+Tab Transition Navigation Helpers.

import type { Radix, SignalTraceRow, WaveSegment } from "../types";
import {
  computeUnsignedDecFromBin,
  formatSegValue,
  parseAnalogNumber,
  stripBinPrefix,
  stripHexPrefix,
} from "./formatters";

/** Search predicate mode supported by the `svWave` toolbar search bar. */
export type WaveSearchMode = "eq" | "neq" | "rising" | "falling" | "any_edge" | "xz";

/** Match timestamp, formatted value, and segment index returned by waveform search. */
export interface WaveSearchResult {
  time: number;
  value: string;
  segmentIndex: number;
}

function parseQueryNumeric(raw: string): bigint | null {
  const s = raw.trim().replace(/_/g, "");
  if (!s) return null;
  try {
    // SV literals: 8'h48, 4'b1010, 8'd18, 8'o77
    const svHex = s.match(/^(?:\d+)?'[sS]?[hH]([0-9a-fA-F]+)$/);
    if (svHex) return BigInt(`0x${svHex[1]}`);
    const svBin = s.match(/^(?:\d+)?'[sS]?[bB]([01]+)$/);
    if (svBin) return BigInt(`0b${svBin[1]}`);
    const svDec = s.match(/^(?:\d+)?'[sS]?[dD](\d+)$/);
    if (svDec) return BigInt(svDec[1]);
    const svOct = s.match(/^(?:\d+)?'[sS]?[oO]([0-7]+)$/);
    if (svOct) return BigInt(`0o${svOct[1]}`);
    if (/^0[xX][0-9a-fA-F]+$/.test(s)) return BigInt(s);
    if (/^0[bB][01]+$/.test(s)) return BigInt(s);
    if (/^0[oO][0-7]+$/.test(s)) return BigInt(s);
    if (/^-?\d+$/.test(s)) return BigInt(s);
    if (/^[0-9a-fA-F]+$/.test(s)) return BigInt(`0x${s}`);
  } catch {
    return null;
  }
  return null;
}

function segmentNumericBigInt(seg: WaveSegment): bigint | null {
  if (seg.has_x || seg.has_z) return null;
  const bin = stripBinPrefix(seg.bin);
  const dec = seg.dec ?? computeUnsignedDecFromBin(bin);
  if (dec !== null && /^-?\d+$/.test(dec)) {
    try {
      return BigInt(dec);
    } catch {
      // fall through
    }
  }
  const hex = stripHexPrefix(seg.hex);
  if (/^[0-9a-fA-F]+$/.test(hex)) {
    try {
      return BigInt(`0x${hex}`);
    } catch {
      return null;
    }
  }
  return null;
}

function segmentMatchesValue(
  seg: WaveSegment,
  width: number,
  radix: Radix,
  query: string,
): boolean {
  const q = query.trim();
  if (!q) return false;
  const lower = q.toLowerCase();

  // Special X/Z literal search
  if (lower === "x" || lower === "xx" || lower.endsWith("'hx") || lower.endsWith("'bx")) {
    return seg.has_x || seg.bit4 === "X";
  }
  if (lower === "z" || lower === "zz" || lower.endsWith("'hz") || lower.endsWith("'bz")) {
    return seg.has_z || seg.bit4 === "Z";
  }

  // Exact formatted string or raw hex/bin match
  const formatted = formatSegValue(seg, width, radix).toLowerCase();
  const hexRaw = stripHexPrefix(seg.hex).toLowerCase();
  const binRaw = stripBinPrefix(seg.bin).toLowerCase();
  const valRaw = seg.value.toLowerCase();
  if (
    formatted === lower ||
    valRaw === lower ||
    hexRaw === lower ||
    `0x${hexRaw}` === lower ||
    binRaw === lower ||
    `0b${binRaw}` === lower ||
    (seg.dec !== null && seg.dec === q)
  ) {
    return true;
  }

  // Numeric equality across radix encodings
  const qNum = parseQueryNumeric(q);
  const sNum = segmentNumericBigInt(seg);
  if (qNum !== null && sNum !== null) {
    return qNum === sNum;
  }

  return formatted.includes(lower) || valRaw.includes(lower);
}

function isRisingEdge(prev: WaveSegment | null, cur: WaveSegment, width: number): boolean {
  if (!prev) return false;
  if (width <= 1) {
    return prev.bit4 === "0" && cur.bit4 === "1";
  }
  const p = parseAnalogNumber(prev);
  const c = parseAnalogNumber(cur);
  return p !== null && c !== null && c > p;
}

function isFallingEdge(prev: WaveSegment | null, cur: WaveSegment, width: number): boolean {
  if (!prev) return false;
  if (width <= 1) {
    return prev.bit4 === "1" && cur.bit4 === "0";
  }
  const p = parseAnalogNumber(prev);
  const c = parseAnalogNumber(cur);
  return p !== null && c !== null && c < p;
}

function isAnyEdge(prev: WaveSegment | null, cur: WaveSegment): boolean {
  if (!prev) return false;
  return prev.value !== cur.value || prev.bin !== cur.bin || prev.bit4 !== cur.bit4;
}

/**
 * Searches `row.segments` forward (`direction === "next"`) or backward (`direction === "prev"`)
 * from `fromTime` for the next matching value, edge, or X/Z state.
 */
export function findNextWaveMatch(
  row: SignalTraceRow | null,
  fromTime: number,
  direction: "next" | "prev",
  mode: WaveSearchMode,
  query: string,
  radix: Radix = "hex",
): WaveSearchResult | null {
  if (!row || row.segments.length === 0) return null;
  if ((mode === "eq" || mode === "neq") && query.trim().length === 0) {
    return null;
  }

  const segs = row.segments;
  const matchesIndex = (idx: number): boolean => {
    const seg = segs[idx];
    const prev = idx > 0 ? segs[idx - 1] : null;
    switch (mode) {
      case "eq":
        return segmentMatchesValue(seg, row.width, radix, query);
      case "neq":
        return !segmentMatchesValue(seg, row.width, radix, query);
      case "rising":
        return isRisingEdge(prev, seg, row.width);
      case "falling":
        return isFallingEdge(prev, seg, row.width);
      case "any_edge":
        return isAnyEdge(prev, seg);
      case "xz":
        return seg.has_x || seg.has_z || seg.bit4 === "X" || seg.bit4 === "Z";
      default:
        return false;
    }
  };

  if (direction === "next") {
    for (let i = 0; i < segs.length; i++) {
      if (segs[i].t_start > fromTime && matchesIndex(i)) {
        return {
          time: segs[i].t_start,
          value: formatSegValue(segs[i], row.width, radix),
          segmentIndex: i,
        };
      }
    }
    return null;
  }

  for (let i = segs.length - 1; i >= 0; i--) {
    if (segs[i].t_start < fromTime && matchesIndex(i)) {
      return {
        time: segs[i].t_start,
        value: formatSegValue(segs[i], row.width, radix),
        segmentIndex: i,
      };
    }
  }
  return null;
}

/** Finds the next or previous transition timestamp on `row` for `Tab` / `Shift+Tab` stepping. */
export function findAdjacentTransition(
  row: SignalTraceRow | null,
  fromTime: number,
  direction: "next" | "prev",
): number | null {
  if (!row || row.segments.length === 0) return null;
  const segs = row.segments;
  if (direction === "next") {
    for (let i = 0; i < segs.length; i++) {
      if (segs[i].t_start > fromTime) {
        return segs[i].t_start;
      }
    }
    return null;
  }
  for (let i = segs.length - 1; i >= 0; i--) {
    if (segs[i].t_start < fromTime) {
      return segs[i].t_start;
    }
  }
  return null;
}
