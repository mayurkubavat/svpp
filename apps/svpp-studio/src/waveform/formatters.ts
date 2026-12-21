// 4-State Radix Formatting (Hex, Bin, Unsigned Dec, Signed Dec, Octal, ASCII),
// Bit-Vector Expansion, Trace Colors/Heights, and Analog Scaling Helpers.

import type {
  Radix,
  SignalTraceRow,
  TraceColorPreset,
  TraceRowHeight,
  WaveSegment,
} from "../types";

/** Built-in per-signal trace color presets selectable in `svWave`. */
export const TRACE_COLOR_PRESETS: readonly {
  id: TraceColorPreset;
  label: string;
  hex: string | null;
}[] = [
  { id: "default", label: "Default", hex: null },
  { id: "indigo", label: "Indigo", hex: "#5856D6" },
  { id: "emerald", label: "Emerald", hex: "#16A34A" },
  { id: "amber", label: "Amber", hex: "#D97706" },
  { id: "rose", label: "Rose", hex: "#E11D48" },
  { id: "cyan", label: "Cyan", hex: "#0891B2" },
  { id: "violet", label: "Violet", hex: "#7C3AED" },
];

/** Pixel heights corresponding to each {@link TraceRowHeight} preset. */
export const ROW_HEIGHT_PX: Record<TraceRowHeight, number> = {
  compact: 22,
  normal: 28,
  tall: 44,
};

/** Resolves a {@link TraceRowHeight} preset to its pixel height (defaults to `"normal"`). */
export function rowHeightPx(height?: TraceRowHeight): number {
  return ROW_HEIGHT_PX[height ?? "normal"] ?? ROW_HEIGHT_PX.normal;
}

/** Resolves a {@link TraceColorPreset} to its CSS hex color string, or `null` for `"default"`. */
export function colorHexForPreset(preset?: TraceColorPreset): string | null {
  if (!preset || preset === "default") return null;
  return TRACE_COLOR_PRESETS.find((c) => c.id === preset)?.hex ?? null;
}

/** Strips SystemVerilog (`N'b`) or `0b` prefixes and underscores from a binary literal string. */
export function stripBinPrefix(raw: string): string {
  return raw.trim().replace(/^(?:0[bB]|\d+'[sS]?[bB])/, "").replace(/_/g, "");
}

/** Strips SystemVerilog (`N'h`) or `0x` prefixes and underscores from a hexadecimal literal string. */
export function stripHexPrefix(raw: string): string {
  return raw.trim().replace(/^(?:0[xX]|\d+'[sS]?[hH])/, "").replace(/_/g, "");
}

function isAllLogicChar(s: string, ch: string): boolean {
  return s.length > 0 && s.toLowerCase().split("").every((c) => c === ch);
}

/** Converts a clean 2-state binary string to an arbitrary-precision unsigned decimal string. */
export function computeUnsignedDecFromBin(bin: string): string | null {
  if (!bin || !/^[01]+$/.test(bin)) return null;
  try {
    return BigInt(`0b${bin}`).toString(10);
  } catch {
    return null;
  }
}

/** Converts a clean 2-state binary string to a two's-complement signed decimal string. */
export function computeSignedDecFromBin(bin: string, width: number): string | null {
  if (!bin || !/^[01]+$/.test(bin)) return null;
  const w = Math.max(width, bin.length);
  const padded = bin.padStart(w, "0");
  try {
    const raw = BigInt(`0b${padded}`);
    if (padded[0] === "1") {
      return (raw - (BigInt(1) << BigInt(w))).toString(10);
    }
    return raw.toString(10);
  } catch {
    return null;
  }
}

/** Converts a 4-state binary string of given bit width into lowercase nibble-aligned hex. */
export function binToHexNormalized(bin: string, width: number): string {
  const w = Math.max(1, width);
  const padCh = bin.length > 0 && /[xXzZ]/.test(bin[0]) ? bin[0].toLowerCase() : "0";
  const padded = bin.length >= w ? bin.slice(bin.length - w) : padCh.repeat(w - bin.length) + bin;
  const nibbles = Math.ceil(w / 4);
  const full = padded.padStart(nibbles * 4, padCh);
  let out = "";
  for (let i = 0; i < full.length; i += 4) {
    const chunk = full.slice(i, i + 4).toLowerCase();
    if (chunk.includes("x")) out += "x";
    else if (chunk.includes("z")) out += "z";
    else out += Number.parseInt(chunk, 2).toString(16);
  }
  return out;
}

/** Converts a 4-state binary string of given bit width into octal digits preserving X/Z. */
export function binToOctNormalized(bin: string, width: number): string {
  const w = Math.max(1, width);
  const padCh = bin.length > 0 && /[xXzZ]/.test(bin[0]) ? bin[0].toLowerCase() : "0";
  const padded = bin.length >= w ? bin.slice(bin.length - w) : padCh.repeat(w - bin.length) + bin;
  const digits = Math.ceil(w / 3);
  const full = padded.padStart(digits * 3, padCh);
  let out = "";
  for (let i = 0; i < full.length; i += 3) {
    const chunk = full.slice(i, i + 3).toLowerCase();
    if (chunk.includes("x")) out += "x";
    else if (chunk.includes("z")) out += "z";
    else out += Number.parseInt(chunk, 2).toString(8);
  }
  return out;
}

function decodeAscii(rawBin: string, width: number): string {
  const bin = stripBinPrefix(rawBin);
  if (!bin || /[xzXZ]/.test(bin)) return `${width}'hx`;
  const padded = bin.padStart(Math.ceil(Math.max(1, bin.length) / 8) * 8, "0");
  let out = "";
  for (let i = 0; i < padded.length; i += 8) {
    const code = Number.parseInt(padded.slice(i, i + 8), 2);
    if (!Number.isFinite(code)) {
      out += "?";
    } else if (code >= 32 && code <= 126) {
      out += String.fromCharCode(code);
    } else {
      out += ".";
    }
  }
  return `"${out}"`;
}

function formatNormalizedBus(
  width: number,
  rawHex: string,
  rawBin: string,
  rawDec: string | null,
  rawSigned: string | null,
  hasX: boolean,
  hasZ: boolean,
  radix: Radix,
  canvasStyle: boolean,
): string {
  const bin = stripBinPrefix(rawBin);
  const hexStripped = stripHexPrefix(rawHex);
  const allX = (bin.length > 0 && isAllLogicChar(bin, "x")) || isAllLogicChar(hexStripped, "x");
  const allZ = (bin.length > 0 && isAllLogicChar(bin, "z")) || isAllLogicChar(hexStripped, "z");

  if (allX) return `${width}'hx`;
  if (allZ) return `${width}'hz`;

  switch (radix) {
    case "bin": {
      const b = bin || hexStripped;
      return canvasStyle ? `0b${b}` : `${width}'b${b}`;
    }
    case "dec": {
      const dec = rawDec ?? computeUnsignedDecFromBin(bin);
      if (dec !== null) return dec;
      return hasX ? `${width}'hx` : hasZ ? `${width}'hz` : rawHex;
    }
    case "signed": {
      const sdec = rawSigned ?? computeSignedDecFromBin(bin, width);
      if (sdec !== null) return sdec;
      return hasX ? `${width}'hx` : hasZ ? `${width}'hz` : rawHex;
    }
    case "oct": {
      if (bin.length > 0) {
        const oct = binToOctNormalized(bin, width);
        if (isAllLogicChar(oct, "x")) return `${width}'ox`;
        if (isAllLogicChar(oct, "z")) return `${width}'oz`;
        return canvasStyle ? `0o${oct}` : `${width}'o${oct}`;
      }
      const n = Number.parseInt(hexStripped, 16);
      if (Number.isFinite(n)) {
        const oct = n.toString(8);
        return canvasStyle ? `0o${oct}` : `${width}'o${oct}`;
      }
      return hasX ? `${width}'ox` : hasZ ? `${width}'oz` : rawHex;
    }
    case "ascii":
      return decodeAscii(bin, width);
    case "hex":
    default: {
      const cleanHex =
        bin.length > 0
          ? binToHexNormalized(bin, width)
          : /^[0-9a-fA-FxXzZ]+$/.test(hexStripped)
            ? hexStripped.toLowerCase()
            : rawHex;
      if (isAllLogicChar(cleanHex, "x")) return `${width}'hx`;
      if (isAllLogicChar(cleanHex, "z")) return `${width}'hz`;
      return canvasStyle ? `0x${cleanHex}` : `${width}'h${cleanHex}`;
    }
  }
}

/** Formats a single waveform segment value for canvas bus pills according to `radix`. */
export function formatSegValue(
  seg: WaveSegment,
  width: number,
  radix: Radix,
  isReal = false,
): string {
  if (isReal) return seg.dec ?? seg.value;
  if (width <= 1) return seg.bit4 ?? seg.value;
  return formatNormalizedBus(
    width,
    seg.hex,
    seg.bin,
    seg.dec,
    seg.signed_dec,
    seg.has_x,
    seg.has_z,
    radix,
    true,
  );
}

/** Formats a signal row's cursor-C1 value for the gutter readout according to `radix`. */
export function formatC1Value(row: SignalTraceRow, radix: Radix): string {
  if (row.is_real) return row.dec_at_c1 ?? row.value_at_c1;
  if (row.width <= 1) return row.value_at_c1;
  return formatNormalizedBus(
    row.width,
    row.hex_at_c1,
    row.bin_at_c1,
    row.dec_at_c1,
    row.signed_dec_at_c1,
    row.has_x_at_c1,
    row.has_z_at_c1,
    radix,
    false,
  );
}

/** Extracts a single 4-state bit (`"0"`, `"1"`, `"X"`, or `"Z"`) at `bitIndex` from a binary string. */
export function extractBitChar(
  bin: string,
  width: number,
  bitIndex: number,
): "0" | "1" | "X" | "Z" {
  const clean = stripBinPrefix(bin);
  const padChar = clean.length > 0 && /[xXzZ]/.test(clean[0]) ? clean[0].toUpperCase() : "0";
  const padded =
    clean.length >= width
      ? clean.slice(clean.length - width)
      : padChar.repeat(width - clean.length) + clean;
  const pos = width - 1 - bitIndex;
  const ch = (padded[pos] ?? "0").toUpperCase();
  if (ch === "1" || ch === "0" || ch === "X" || ch === "Z") return ch;
  return "X";
}

/** Synthesizes a 1-bit {@link SignalTraceRow} for bit `bitIndex` of an expanded multi-bit bus. */
export function synthesizeBitRow(parent: SignalTraceRow, bitIndex: number): SignalTraceRow {
  const c1Bit = extractBitChar(parent.bin_at_c1, parent.width, bitIndex);
  const segs: WaveSegment[] = parent.segments.map((seg) => {
    const b = extractBitChar(seg.bin, parent.width, bitIndex);
    return {
      t_start: seg.t_start,
      t_end: seg.t_end,
      value: `1'b${b.toLowerCase()}`,
      hex: b.toLowerCase(),
      bin: b.toLowerCase(),
      dec: b === "0" || b === "1" ? b : null,
      signed_dec: b === "0" || b === "1" ? b : null,
      bit4: b,
      has_x: b === "X",
      has_z: b === "Z",
      forced: seg.forced,
    };
  });
  return {
    path: `${parent.path}[${bitIndex}]`,
    scope: parent.scope,
    name: `${parent.name}[${bitIndex}]`,
    width: 1,
    signed: false,
    in_cone: parent.in_cone,
    value_at_c1: `1'b${c1Bit.toLowerCase()}`,
    hex_at_c1: c1Bit.toLowerCase(),
    bin_at_c1: c1Bit.toLowerCase(),
    dec_at_c1: c1Bit === "0" || c1Bit === "1" ? c1Bit : null,
    signed_dec_at_c1: c1Bit === "0" || c1Bit === "1" ? c1Bit : null,
    has_x_at_c1: c1Bit === "X",
    has_z_at_c1: c1Bit === "Z",
    transitions: segs.length,
    segments: segs,
  };
}

/** Parses a 4-state segment to a finite numeric value for analog plotting (or null on X/Z). */
export function parseAnalogNumber(seg: WaveSegment, signed = false): number | null {
  if (seg.has_x || seg.has_z) return null;
  if (signed && seg.signed_dec !== null && seg.signed_dec !== "") {
    const n = Number(seg.signed_dec);
    if (Number.isFinite(n)) return n;
  }
  if (!signed && seg.dec !== null && seg.dec !== "") {
    const n = Number(seg.dec);
    if (Number.isFinite(n)) return n;
  }
  if (seg.value !== "" && /^[+-]?(\d+\.?\d*|\.\d+)([eE][+-]?\d+)?$/.test(seg.value.trim())) {
    const n = Number(seg.value);
    if (Number.isFinite(n)) return n;
  }
  const cleanBin = stripBinPrefix(seg.bin);
  const fromBin = signed
    ? computeSignedDecFromBin(cleanBin, Math.max(1, cleanBin.length))
    : computeUnsignedDecFromBin(cleanBin);
  if (fromBin !== null) {
    const n = Number(fromBin);
    if (Number.isFinite(n)) return n;
  }
  const parsed = Number.parseInt(stripHexPrefix(seg.hex), 16);
  return Number.isFinite(parsed) ? parsed : null;
}

/** Computes auto-scaled `[minVal, maxVal]` range across numeric segments for analog curves. */
export function computeAnalogScale(
  segments: readonly WaveSegment[],
  signed = false,
): { minVal: number; maxVal: number; span: number } {
  let minVal = Number.POSITIVE_INFINITY;
  let maxVal = Number.NEGATIVE_INFINITY;
  for (const seg of segments) {
    const n = parseAnalogNumber(seg, signed);
    if (n !== null) {
      if (n < minVal) minVal = n;
      if (n > maxVal) maxVal = n;
    }
  }
  if (!Number.isFinite(minVal) || !Number.isFinite(maxVal)) {
    return { minVal: 0, maxVal: 1, span: 1 };
  }
  if (minVal === maxVal) {
    const lo = Math.min(0, minVal);
    const hi = minVal === 0 ? 1 : maxVal;
    return { minVal: lo, maxVal: hi, span: Math.max(1, hi - lo) };
  }
  return { minVal, maxVal, span: Math.max(1e-9, maxVal - minVal) };
}
