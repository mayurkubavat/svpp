// High-DPI Interactive 4-State Waveform Viewer (`<canvas>` + signal gutter):
// - 1-bit scalars: `0` bottom rail, `1` top rail, `X` red hatched box, `Z` amber mid-line
// - Multi-bit buses: hexagonal envelopes (`hex` | `bin` | `dec` | `signed` | `ascii`) or Analog Step
// - Explorer -> Waveform drag-and-drop (signals, buses, whole scopes) with visual drop highlight
// - Vertical drag-and-drop trace reordering + collapsible/renamable named Signal Groups
// - Multi-bit vector expansion (`sig[N-1]..sig[0]`) with real per-bit 4-state waveforms
// - Right-click floating Trace Context Menu (Radix, Color, Digital/Analog, Cone, X-Origin, Force, Group, Remove)

import { useCallback, useEffect, useMemo, useRef, useState } from "react";
import { DND_SIGNALS_MIME } from "./DesignTree";
import { FolderPlusIcon } from "./Icons";
import { readWaveformPalette, type ThemeId } from "../themes";
import type {
  Radix,
  SignalTraceRow,
  TraceColorPreset,
  TraceDisplayMode,
  TraceGroup,
  TraceSignalConfig,
  UiAnnotation,
  WaveSegment,
  WaveformWindowPayload,
} from "../types";

const RULER_H = 26;
const ROW_H = 30;
const HEX_BEVEL = 5;
const DND_REORDER_MIME = "application/x-svpp-reorder";

export const TRACE_COLOR_PRESETS: readonly { id: TraceColorPreset; label: string; hex: string | null }[] = [
  { id: "default", label: "Default", hex: null },
  { id: "indigo", label: "Indigo", hex: "#5856D6" },
  { id: "emerald", label: "Emerald", hex: "#16A34A" },
  { id: "amber", label: "Amber", hex: "#D97706" },
  { id: "rose", label: "Rose", hex: "#E11D48" },
  { id: "cyan", label: "Cyan", hex: "#0891B2" },
  { id: "violet", label: "Violet", hex: "#7C3AED" },
];

function colorHexForPreset(preset?: TraceColorPreset): string | null {
  if (!preset || preset === "default") return null;
  return TRACE_COLOR_PRESETS.find((c) => c.id === preset)?.hex ?? null;
}

function stripBinPrefix(raw: string): string {
  return raw.trim().replace(/^(?:0[bB]|\d+'[sS]?[bB])/, "").replace(/_/g, "");
}

function stripHexPrefix(raw: string): string {
  return raw.trim().replace(/^(?:0[xX]|\d+'[sS]?[hH])/, "").replace(/_/g, "");
}

function isAllLogicChar(s: string, ch: string): boolean {
  return s.length > 0 && s.toLowerCase().split("").every((c) => c === ch);
}

function computeUnsignedDecFromBin(bin: string): string | null {
  if (!bin || !/^[01]+$/.test(bin)) return null;
  try {
    return BigInt(`0b${bin}`).toString(10);
  } catch {
    return null;
  }
}

function computeSignedDecFromBin(bin: string, width: number): string | null {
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

function binToHexNormalized(bin: string, width: number): string {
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

export function formatSegValue(seg: WaveSegment, width: number, radix: Radix): string {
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

export function formatC1Value(row: SignalTraceRow, radix: Radix): string {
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

function extractBitChar(bin: string, width: number, bitIndex: number): "0" | "1" | "X" | "Z" {
  const clean = stripBinPrefix(bin);
  const padChar = clean.length > 0 && /[xXzZ]/.test(clean[0]) ? clean[0].toUpperCase() : "0";
  const padded = clean.length >= width ? clean.slice(clean.length - width) : padChar.repeat(width - clean.length) + clean;
  const pos = width - 1 - bitIndex;
  const ch = (padded[pos] ?? "0").toUpperCase();
  if (ch === "1" || ch === "0" || ch === "X" || ch === "Z") return ch;
  return "X";
}

function synthesizeBitRow(parent: SignalTraceRow, bitIndex: number): SignalTraceRow {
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

function niceTickStep(span: number, widthPx: number): number {
  const approxCount = Math.max(3, Math.floor(widthPx / 95));
  const raw = span / approxCount;
  const pow = Math.pow(10, Math.floor(Math.log10(Math.max(1, raw))));
  const frac = raw / pow;
  const mult = frac <= 1 ? 1 : frac <= 2 ? 2 : frac <= 5 ? 5 : 10;
  return Math.max(1, Math.round(mult * pow));
}

function parseAnalogNumber(seg: WaveSegment): number | null {
  if (seg.has_x || seg.has_z) return null;
  if (seg.dec !== null && seg.dec !== "") {
    const n = Number(seg.dec);
    if (Number.isFinite(n)) return n;
  }
  const fromBin = computeUnsignedDecFromBin(stripBinPrefix(seg.bin));
  if (fromBin !== null) {
    const n = Number(fromBin);
    if (Number.isFinite(n)) return n;
  }
  const parsed = Number.parseInt(stripHexPrefix(seg.hex), 16);
  return Number.isFinite(parsed) ? parsed : null;
}

type DisplayRow =
  | { kind: "group"; group: TraceGroup; memberCount: number }
  | { kind: "signal"; row: SignalTraceRow; cfg: TraceSignalConfig; isExpanded: boolean; rawIndex: number }
  | { kind: "bit"; parentPath: string; bitIndex: number; row: SignalTraceRow; cfg: TraceSignalConfig };

interface ContextMenuState {
  x: number;
  y: number;
  path: string;
}

export function TraceView({
  waveform,
  annotations,
  radix,
  theme,
  selectedSignal,
  traceGroups = [],
  traceSignalConfigs = {},
  expandedBuses = [],
  onSelectSignal,
  onFocusTime,
  onZoomBy,
  onReorderSignal,
  onMoveSignalTo,
  onAddSignals,
  onRemoveSignal,
  onRunCone,
  onRunXOrigin,
  onOpenForce,
  onSetSignalConfig,
  onToggleExpandBus,
  onCreateGroup,
  onRenameGroup,
  onToggleGroup,
  onDeleteGroup,
  onAssignSignalGroup,
}: {
  waveform: WaveformWindowPayload | null;
  annotations: UiAnnotation[];
  radix: Radix;
  theme: ThemeId;
  selectedSignal: string | null;
  traceGroups?: TraceGroup[];
  traceSignalConfigs?: Record<string, TraceSignalConfig>;
  expandedBuses?: string[];
  onSelectSignal: (path: string) => void;
  onFocusTime: (tStart: number, tEnd: number, c1: number | null, c2: number | null) => void;
  onZoomBy: (factor: number, anchorTime?: number) => void;
  onReorderSignal: (path: string, delta: -1 | 1) => void;
  onMoveSignalTo?: (fromPath: string, toPath: string) => void;
  onAddSignals?: (paths: string[]) => void;
  onRemoveSignal: (path: string) => void;
  onRunCone: (path: string) => void;
  onRunXOrigin: (path: string) => void;
  onOpenForce?: (path: string) => void;
  onSetSignalConfig?: (path: string, partial: Partial<TraceSignalConfig>) => void;
  onToggleExpandBus?: (path: string) => void;
  onCreateGroup?: (name: string, initialSignal?: string) => string;
  onRenameGroup?: (groupId: string, name: string) => void;
  onToggleGroup?: (groupId: string) => void;
  onDeleteGroup?: (groupId: string) => void;
  onAssignSignalGroup?: (path: string, groupId: string | null) => void;
}) {
  const canvasHostRef = useRef<HTMLDivElement>(null);
  const canvasRef = useRef<HTMLCanvasElement>(null);
  const [canvasW, setCanvasW] = useState(640);
  const [dropActive, setDropActive] = useState(false);
  const [dragOverRowPath, setDragOverRowPath] = useState<string | null>(null);
  const [contextMenu, setContextMenu] = useState<ContextMenuState | null>(null);
  const [renamingGroupId, setRenamingGroupId] = useState<string | null>(null);
  const [renameDraft, setRenameDraft] = useState("");
  const [newGroupDraft, setNewGroupDraft] = useState("");
  const [addingGroup, setAddingGroup] = useState(false);
  const dragRef = useRef<{
    startX: number;
    origStart: number;
    origEnd: number;
    moved: boolean;
  } | null>(null);

  const rows = waveform?.rows ?? [];
  const tStart = waveform?.t_start ?? 0;
  const tEnd = Math.max(tStart + 1, waveform?.t_end ?? 100);
  const endMax = Math.max(20, waveform?.end_time ?? 100);
  const c1 = waveform?.cursor_primary ?? null;
  const c2 = waveform?.cursor_secondary ?? null;

  const expandedSet = useMemo(() => new Set(expandedBuses), [expandedBuses]);

  const displayRows: DisplayRow[] = useMemo(() => {
    const out: DisplayRow[] = [];
    const groupedMap = new Map<string, { row: SignalTraceRow; rawIndex: number }[]>();
    const ungrouped: { row: SignalTraceRow; rawIndex: number }[] = [];

    const validGroupIds = new Set(traceGroups.map((g) => g.id));
    rows.forEach((row, rawIndex) => {
      const gid = traceSignalConfigs[row.path]?.groupId ?? null;
      if (gid && validGroupIds.has(gid)) {
        const list = groupedMap.get(gid) ?? [];
        list.push({ row, rawIndex });
        groupedMap.set(gid, list);
      } else {
        ungrouped.push({ row, rawIndex });
      }
    });

    const pushSignalAndBits = (row: SignalTraceRow, rawIndex: number) => {
      const cfg = traceSignalConfigs[row.path] ?? {};
      const isExpanded = row.width > 1 && expandedSet.has(row.path);
      out.push({ kind: "signal", row, cfg, isExpanded, rawIndex });
      if (isExpanded) {
        const maxBits = Math.min(row.width, 32);
        for (let b = maxBits - 1; b >= 0; b--) {
          out.push({
            kind: "bit",
            parentPath: row.path,
            bitIndex: b,
            row: synthesizeBitRow(row, b),
            cfg,
          });
        }
      }
    };

    for (const grp of traceGroups) {
      const members = groupedMap.get(grp.id) ?? [];
      out.push({ kind: "group", group: grp, memberCount: members.length });
      if (!grp.collapsed) {
        for (const m of members) {
          pushSignalAndBits(m.row, m.rawIndex);
        }
      }
    }

    for (const u of ungrouped) {
      pushSignalAndBits(u.row, u.rawIndex);
    }
    return out;
  }, [rows, traceGroups, traceSignalConfigs, expandedSet]);

  const totalH = RULER_H + Math.max(1, displayRows.length) * ROW_H + 8;

  useEffect(() => {
    const host = canvasHostRef.current;
    if (!host) return;
    const measure = () => setCanvasW(Math.max(280, Math.floor(host.clientWidth)));
    measure();
    if (typeof ResizeObserver !== "undefined") {
      const ro = new ResizeObserver(measure);
      ro.observe(host);
      return () => ro.disconnect();
    }
    window.addEventListener("resize", measure);
    return () => window.removeEventListener("resize", measure);
  }, []);

  useEffect(() => {
    if (!contextMenu) return;
    const onDown = (e: MouseEvent) => {
      const target = e.target as HTMLElement | null;
      if (target?.closest('[data-testid="trace-context-menu"]')) return;
      setContextMenu(null);
    };
    const onKey = (e: KeyboardEvent) => {
      if (e.key === "Escape") setContextMenu(null);
    };
    document.addEventListener("mousedown", onDown);
    document.addEventListener("keydown", onKey);
    return () => {
      document.removeEventListener("mousedown", onDown);
      document.removeEventListener("keydown", onKey);
    };
  }, [contextMenu]);

  const timeToX = useCallback(
    (t: number) => ((t - tStart) / Math.max(1, tEnd - tStart)) * canvasW,
    [tStart, tEnd, canvasW],
  );

  const xToTime = useCallback(
    (x: number) => {
      const rel = Math.max(0, Math.min(1, x / Math.max(1, canvasW)));
      return Math.round(tStart + rel * (tEnd - tStart));
    },
    [tStart, tEnd, canvasW],
  );

  // Paint crisp HiDPI 4-state + analog waveforms.
  useEffect(() => {
    const canvas = canvasRef.current;
    if (!canvas) return;
    const ctx = canvas.getContext("2d");
    if (!ctx) return;

    const dpr = Math.max(1, Math.min(3, window.devicePixelRatio || 1));
    canvas.width = Math.round(canvasW * dpr);
    canvas.height = Math.round(totalH * dpr);
    ctx.setTransform(dpr, 0, 0, dpr, 0, 0);

    const pal = readWaveformPalette(theme);

    ctx.fillStyle = pal.bg;
    ctx.fillRect(0, 0, canvasW, totalH);
    ctx.fillStyle = pal.rulerBg;
    ctx.fillRect(0, 0, canvasW, RULER_H);
    ctx.strokeStyle = pal.border;
    ctx.beginPath();
    ctx.moveTo(0, RULER_H + 0.5);
    ctx.lineTo(canvasW, RULER_H + 0.5);
    ctx.stroke();

    const step = niceTickStep(tEnd - tStart, canvasW);
    const firstTick = Math.ceil(tStart / step) * step;
    ctx.font = '11px "IBM Plex Mono", ui-monospace, SFMono-Regular, Menlo, monospace';
    ctx.textBaseline = "middle";
    for (let t = firstTick; t <= tEnd; t += step) {
      const x = Math.round(timeToX(t)) + 0.5;
      ctx.strokeStyle = pal.grid;
      ctx.beginPath();
      ctx.moveTo(x, RULER_H);
      ctx.lineTo(x, totalH);
      ctx.stroke();

      ctx.strokeStyle = pal.muted;
      ctx.beginPath();
      ctx.moveTo(x, RULER_H - 5);
      ctx.lineTo(x, RULER_H);
      ctx.stroke();

      ctx.fillStyle = pal.muted;
      ctx.fillText(String(t), x + 3, RULER_H / 2);
    }

    displayRows.forEach((drow, idx) => {
      const y0 = RULER_H + idx * ROW_H;
      const top = y0 + 5;
      const bot = y0 + ROW_H - 5;
      const mid = (top + bot) / 2;

      if (drow.kind === "group") {
        ctx.fillStyle = pal.rulerBg;
        ctx.fillRect(0, y0, canvasW, ROW_H);
        ctx.strokeStyle = pal.border;
        ctx.beginPath();
        ctx.moveTo(0, y0 + ROW_H + 0.5);
        ctx.lineTo(canvasW, y0 + ROW_H + 0.5);
        ctx.stroke();
        return;
      }

      const row = drow.row;
      const cfg = drow.cfg;
      const rowRadix: Radix = cfg.radix ?? radix;
      const customHex = colorHexForPreset(cfg.color);
      const displayMode: TraceDisplayMode = cfg.displayMode ?? "digital";

      if (row.in_cone) {
        ctx.fillStyle = pal.rowCone;
        ctx.fillRect(0, y0, canvasW, ROW_H);
      } else if (idx % 2 === 1) {
        ctx.fillStyle = pal.rowAlt;
        ctx.fillRect(0, y0, canvasW, ROW_H);
      }

      ctx.strokeStyle = pal.grid;
      ctx.beginPath();
      ctx.moveTo(0, y0 + ROW_H + 0.5);
      ctx.lineTo(canvasW, y0 + ROW_H + 0.5);
      ctx.stroke();

      if (displayMode === "analog" && row.width > 1) {
        // Stepped analog plot scaled to observed max value (or bit width).
        let maxVal = 1;
        for (const seg of row.segments) {
          const n = parseAnalogNumber(seg);
          if (n !== null && n > maxVal) maxVal = n;
        }
        const strokeColor = customHex ?? pal.busStroke;
        let prevY: number | null = null;
        for (const seg of row.segments) {
          const x1 = Math.max(0, timeToX(seg.t_start));
          const x2 = Math.min(canvasW, timeToX(seg.t_end));
          if (x2 <= x1 + 0.25) continue;
          const n = parseAnalogNumber(seg);
          if (n === null) {
            ctx.fillStyle = pal.xFill;
            ctx.fillRect(x1, top, x2 - x1, bot - top);
            ctx.strokeStyle = pal.x;
            ctx.lineWidth = 1.2;
            ctx.strokeRect(x1, top, x2 - x1, bot - top);
            prevY = mid;
          } else {
            const norm = Math.max(0, Math.min(1, n / maxVal));
            const y = bot - norm * (bot - top);
            ctx.fillStyle = pal.busFill;
            ctx.fillRect(x1, y, x2 - x1, bot - y);
            ctx.strokeStyle = strokeColor;
            ctx.lineWidth = 1.75;
            ctx.beginPath();
            if (prevY !== null && prevY !== y) {
              ctx.moveTo(x1, prevY);
              ctx.lineTo(x1, y);
            }
            ctx.moveTo(x1, y);
            ctx.lineTo(x2, y);
            ctx.stroke();
            prevY = y;
          }
        }
        return;
      }

      let prevY: number | null = null;
      for (const seg of row.segments) {
        const x1 = Math.max(0, timeToX(seg.t_start));
        const x2 = Math.min(canvasW, timeToX(seg.t_end));
        if (x2 <= x1 + 0.25) continue;

        if (row.width <= 1) {
          if (seg.has_x || seg.bit4 === "X") {
            ctx.fillStyle = pal.xFill;
            ctx.fillRect(x1, top, x2 - x1, bot - top);
            ctx.save();
            ctx.beginPath();
            ctx.rect(x1, top, x2 - x1, bot - top);
            ctx.clip();
            ctx.strokeStyle = pal.x;
            ctx.lineWidth = 1;
            for (let hx = x1 - (bot - top); hx < x2 + (bot - top); hx += 6) {
              ctx.beginPath();
              ctx.moveTo(hx, bot);
              ctx.lineTo(hx + (bot - top), top);
              ctx.stroke();
            }
            ctx.restore();
            ctx.strokeStyle = pal.x;
            ctx.lineWidth = 1.5;
            ctx.strokeRect(x1, top, x2 - x1, bot - top);
            prevY = mid;
          } else if (seg.has_z || seg.bit4 === "Z") {
            ctx.fillStyle = pal.zFill;
            ctx.fillRect(x1, mid - 3, x2 - x1, 6);
            ctx.strokeStyle = pal.z;
            ctx.lineWidth = 1.75;
            ctx.beginPath();
            if (prevY !== null && prevY !== mid) {
              ctx.moveTo(x1, prevY);
              ctx.lineTo(x1, mid);
            }
            ctx.moveTo(x1, mid);
            ctx.lineTo(x2, mid);
            ctx.stroke();
            prevY = mid;
          } else {
            const isOne = seg.bit4 === "1";
            const y = isOne ? top : bot;
            ctx.strokeStyle = customHex ?? (isOne ? pal.one : pal.zero);
            ctx.lineWidth = 1.75;
            ctx.beginPath();
            if (prevY !== null && prevY !== y) {
              ctx.moveTo(x1, prevY);
              ctx.lineTo(x1, y);
            }
            ctx.moveTo(x1, y);
            ctx.lineTo(x2, y);
            ctx.stroke();
            prevY = y;
          }
        } else {
          const w = x2 - x1;
          const bevel = Math.min(HEX_BEVEL, w / 3);
          ctx.beginPath();
          ctx.moveTo(x1, mid);
          ctx.lineTo(x1 + bevel, top);
          ctx.lineTo(x2 - bevel, top);
          ctx.lineTo(x2, mid);
          ctx.lineTo(x2 - bevel, bot);
          ctx.lineTo(x1 + bevel, bot);
          ctx.closePath();

          if (seg.has_x) {
            ctx.fillStyle = pal.xFill;
            ctx.fill();
            ctx.save();
            ctx.clip();
            ctx.strokeStyle = pal.x;
            ctx.lineWidth = 0.85;
            for (let hx = x1 - (bot - top); hx < x2 + (bot - top); hx += 7) {
              ctx.beginPath();
              ctx.moveTo(hx, bot);
              ctx.lineTo(hx + (bot - top), top);
              ctx.stroke();
            }
            ctx.restore();
            ctx.strokeStyle = pal.x;
          } else if (seg.has_z) {
            ctx.fillStyle = pal.zFill;
            ctx.fill();
            ctx.strokeStyle = pal.z;
          } else {
            ctx.fillStyle = pal.busFill;
            ctx.fill();
            ctx.strokeStyle = customHex ?? pal.busStroke;
          }
          ctx.lineWidth = 1.3;
          ctx.stroke();

          if (w > 26) {
            const label = formatSegValue(seg, row.width, rowRadix);
            ctx.fillStyle = seg.has_x ? pal.x : seg.has_z ? pal.z : pal.text;
            ctx.save();
            ctx.beginPath();
            ctx.rect(x1 + bevel + 2, top, Math.max(0, w - bevel * 2 - 4), bot - top);
            ctx.clip();
            ctx.fillText(label, x1 + bevel + 4, mid + 0.5);
            ctx.restore();
          }
        }
      }
    });

    for (const ann of annotations) {
      if (ann.time < tStart || ann.time > tEnd) continue;
      const x = Math.round(timeToX(ann.time)) + 0.5;
      const col =
        ann.severity === "error"
          ? pal.annErr
          : ann.severity === "warning"
            ? pal.annWarn
            : pal.annInfo;
      ctx.save();
      ctx.strokeStyle = col;
      ctx.setLineDash([4, 3]);
      ctx.lineWidth = 1.25;
      ctx.beginPath();
      ctx.moveTo(x, RULER_H);
      ctx.lineTo(x, totalH);
      ctx.stroke();
      ctx.restore();
    }

    if (c2 !== null && c2 >= tStart && c2 <= tEnd) {
      const x = Math.round(timeToX(c2)) + 0.5;
      ctx.save();
      ctx.strokeStyle = pal.c2;
      ctx.setLineDash([5, 3]);
      ctx.lineWidth = 1.5;
      ctx.beginPath();
      ctx.moveTo(x, 0);
      ctx.lineTo(x, totalH);
      ctx.stroke();
      ctx.restore();
    }

    if (c1 !== null && c1 >= tStart && c1 <= tEnd) {
      const x = Math.round(timeToX(c1)) + 0.5;
      ctx.strokeStyle = pal.c1;
      ctx.lineWidth = 1.75;
      ctx.beginPath();
      ctx.moveTo(x, 0);
      ctx.lineTo(x, totalH);
      ctx.stroke();
    }
  }, [displayRows, annotations, canvasW, totalH, tStart, tEnd, c1, c2, radix, theme, timeToX]);

  const extractDroppedSignals = (dt: DataTransfer | null): string[] => {
    if (!dt) return [];
    const custom = dt.getData(DND_SIGNALS_MIME);
    if (custom) {
      try {
        const parsed = JSON.parse(custom);
        if (Array.isArray(parsed)) return parsed.filter((s): s is string => typeof s === "string" && s.length > 0);
      } catch {
        // fallback below
      }
    }
    const plain = dt.getData("text/plain");
    if (plain) {
      return plain
        .split(/\r?\n/)
        .map((s) => s.trim())
        .filter(Boolean);
    }
    return [];
  };

  const onContainerDragOver = (e: React.DragEvent) => {
    e.preventDefault();
    setDropActive(true);
  };

  const onContainerDragLeave = (e: React.DragEvent) => {
    if (e.currentTarget.contains(e.relatedTarget as Node | null)) return;
    setDropActive(false);
    setDragOverRowPath(null);
  };

  const onContainerDrop = (e: React.DragEvent) => {
    e.preventDefault();
    setDropActive(false);
    setDragOverRowPath(null);
    const reorderFrom = e.dataTransfer?.getData(DND_REORDER_MIME);
    if (reorderFrom) return;
    const dropped = extractDroppedSignals(e.dataTransfer);
    if (dropped.length > 0 && onAddSignals) {
      onAddSignals(dropped);
    }
  };

  const onWheel = (e: React.WheelEvent<HTMLCanvasElement>) => {
    e.preventDefault();
    const rect = e.currentTarget.getBoundingClientRect();
    const anchor = xToTime(e.clientX - rect.left);
    const factor = e.deltaY < 0 ? 0.78 : 1.28;
    onZoomBy(factor, anchor);
  };

  const onMouseDown = (e: React.MouseEvent<HTMLCanvasElement>) => {
    if (e.button === 2) return;
    dragRef.current = {
      startX: e.clientX,
      origStart: tStart,
      origEnd: tEnd,
      moved: false,
    };
  };

  const onMouseMove = (e: React.MouseEvent<HTMLCanvasElement>) => {
    const drag = dragRef.current;
    if (!drag) return;
    const dx = e.clientX - drag.startX;
    if (Math.abs(dx) > 4) drag.moved = true;
    if (!drag.moved) return;
    const span = drag.origEnd - drag.origStart;
    const dt = Math.round((-dx / Math.max(1, canvasW)) * span);
    let ns = drag.origStart + dt;
    let ne = drag.origEnd + dt;
    if (ns < 0) {
      ne -= ns;
      ns = 0;
    }
    if (ne > endMax) {
      ns = Math.max(0, endMax - span);
      ne = endMax;
    }
    onFocusTime(ns, Math.max(ns + 1, ne), c1, c2);
  };

  const onMouseUp = (e: React.MouseEvent<HTMLCanvasElement>) => {
    const drag = dragRef.current;
    dragRef.current = null;
    if (!drag || drag.moved) return;
    const rect = e.currentTarget.getBoundingClientRect();
    const clickedT = xToTime(e.clientX - rect.left);
    if (e.shiftKey) {
      onFocusTime(tStart, tEnd, c1, clickedT);
    } else {
      onFocusTime(tStart, tEnd, clickedT, c2);
    }
  };

  const openContextMenuFor = (e: React.MouseEvent, path: string) => {
    e.preventDefault();
    e.stopPropagation();
    onSelectSignal(path);
    const clampedX = Math.min(e.clientX, Math.max(12, window.innerWidth - 240));
    const clampedY = Math.min(e.clientY, Math.max(12, window.innerHeight - 340));
    setContextMenu({ x: clampedX, y: clampedY, path });
  };

  const ctxRow = contextMenu ? rows.find((r) => r.path === contextMenu.path) ?? null : null;
  const ctxCfg: TraceSignalConfig = contextMenu ? (traceSignalConfigs[contextMenu.path] ?? {}) : {};

  return (
    <div
      className={`trace-wrap ${dropActive ? "trace-drop-active" : ""}`}
      data-testid="trace-view"
      data-drop-active={dropActive ? "true" : "false"}
      onDragOver={onContainerDragOver}
      onDragLeave={onContainerDragLeave}
      onDrop={onContainerDrop}
    >
      {dropActive && (
        <div className="trace-drop-banner small strong" data-testid="trace-drop-indicator">
          Drop signal or scope to add to Waveform
        </div>
      )}

      {annotations.length > 0 && (
        <div className="trace-overlay-row" role="region" aria-label="Timeline annotations">
          <span className="small muted">Annotations:</span>
          {annotations.map((ann) => (
            <button
              key={ann.id}
              type="button"
              className={`ann-chip ${ann.severity === "error" ? "ann-danger" : ann.severity === "warning" ? "ann-warn" : ""}`}
              title={`Jump to t=${ann.time}${ann.signal_path ? ` (${ann.signal_path})` : ""}`}
              onClick={() => {
                const span = Math.max(30, tEnd - tStart);
                const ns = Math.max(0, ann.time - Math.floor(span / 4));
                const ne = Math.min(endMax, Math.max(ns + 20, ns + span));
                onFocusTime(ns, ne, ann.time, c2);
                if (ann.signal_path) onSelectSignal(ann.signal_path);
              }}
            >
              t={ann.time} · {ann.label}
            </button>
          ))}
        </div>
      )}

      <div className="trace-grid">
        <div className="trace-labels" aria-label="Watched signals">
          <div className="trace-label-head small muted">
            <span>Signal</span>
            <span className="spacer" />
            {addingGroup ? (
              <form
                className="trace-group-inline-form"
                onSubmit={(e) => {
                  e.preventDefault();
                  const nm = newGroupDraft.trim();
                  if (nm && onCreateGroup) {
                    onCreateGroup(nm);
                  }
                  setNewGroupDraft("");
                  setAddingGroup(false);
                }}
              >
                <input
                  className="trace-group-input small"
                  aria-label="New signal group name"
                  placeholder="Group name…"
                  autoFocus
                  value={newGroupDraft}
                  onChange={(e) => setNewGroupDraft(e.target.value)}
                  onKeyDown={(e) => {
                    if (e.key === "Escape") {
                      setAddingGroup(false);
                      setNewGroupDraft("");
                    }
                  }}
                />
                <button type="submit" className="icon-tiny" aria-label="Create signal group">
                  ✓
                </button>
              </form>
            ) : (
              <button
                type="button"
                className="icon-tiny trace-add-group-btn"
                aria-label="New Signal Group"
                data-testid="trace-new-group-btn"
                title="Create named signal group"
                onClick={() => setAddingGroup(true)}
              >
                <FolderPlusIcon size={12} />
              </button>
            )}
            <span>@ C1</span>
          </div>

          {displayRows.length === 0 ? (
            <p className="empty small">Drag signals or scopes from Design Tree.</p>
          ) : (
            displayRows.map((drow) => {
              if (drow.kind === "group") {
                const { group, memberCount } = drow;
                const isRenaming = renamingGroupId === group.id;
                return (
                  <div
                    key={`grp-${group.id}`}
                    className="trace-group-row"
                    data-testid={`trace-group-${group.id}`}
                    onDragOver={(e) => {
                      e.preventDefault();
                      e.stopPropagation();
                    }}
                    onDrop={(e) => {
                      e.preventDefault();
                      e.stopPropagation();
                      setDropActive(false);
                      const reorderFrom = e.dataTransfer?.getData(DND_REORDER_MIME);
                      if (reorderFrom && onAssignSignalGroup) {
                        onAssignSignalGroup(reorderFrom, group.id);
                        return;
                      }
                      const dropped = extractDroppedSignals(e.dataTransfer);
                      if (dropped.length > 0) {
                        onAddSignals?.(dropped);
                        for (const p of dropped) onAssignSignalGroup?.(p, group.id);
                      }
                    }}
                  >
                    <button
                      type="button"
                      className="icon-tiny"
                      aria-label={`${group.collapsed ? "Expand" : "Collapse"} group ${group.name}`}
                      data-testid={`trace-group-toggle-${group.id}`}
                      onClick={() => onToggleGroup?.(group.id)}
                    >
                      {group.collapsed ? "▸" : "▾"}
                    </button>
                    {isRenaming ? (
                      <form
                        className="trace-group-inline-form"
                        onSubmit={(e) => {
                          e.preventDefault();
                          if (renameDraft.trim()) onRenameGroup?.(group.id, renameDraft.trim());
                          setRenamingGroupId(null);
                        }}
                      >
                        <input
                          className="trace-group-input small"
                          aria-label="Rename group"
                          autoFocus
                          value={renameDraft}
                          onChange={(e) => setRenameDraft(e.target.value)}
                          onBlur={() => {
                            if (renameDraft.trim()) onRenameGroup?.(group.id, renameDraft.trim());
                            setRenamingGroupId(null);
                          }}
                        />
                      </form>
                    ) : (
                      <span
                        className="strong ellipsis small"
                        onDoubleClick={() => {
                          setRenamingGroupId(group.id);
                          setRenameDraft(group.name);
                        }}
                      >
                        {group.name}
                      </span>
                    )}
                    <span className="muted mono small">({memberCount})</span>
                    <span className="spacer" />
                    <button
                      type="button"
                      className="icon-tiny"
                      aria-label={`Rename group ${group.name}`}
                      title="Rename group"
                      onClick={() => {
                        setRenamingGroupId(group.id);
                        setRenameDraft(group.name);
                      }}
                    >
                      ✎
                    </button>
                    <button
                      type="button"
                      className="icon-tiny"
                      aria-label={`Delete group ${group.name}`}
                      title="Delete group (ungroups traces)"
                      onClick={() => onDeleteGroup?.(group.id)}
                    >
                      ×
                    </button>
                  </div>
                );
              }

              if (drow.kind === "bit") {
                const bitRow = drow.row;
                return (
                  <div
                    key={bitRow.path}
                    className="trace-label-row trace-bit-row"
                    data-testid={`trace-bit-row-${bitRow.path}`}
                    onClick={() => onSelectSignal(drow.parentPath)}
                  >
                    <span className="trace-bit-indent mono muted">└</span>
                    <span className="trace-sig-name mono ellipsis" title={bitRow.path}>
                      {bitRow.name}
                    </span>
                    <span
                      className={`trace-sig-val mono ${bitRow.has_x_at_c1 ? "val-x" : bitRow.has_z_at_c1 ? "val-z" : ""}`}
                    >
                      {bitRow.value_at_c1}
                    </span>
                  </div>
                );
              }

              const { row, cfg, isExpanded, rawIndex } = drow;
              const rowRadix: Radix = cfg.radix ?? radix;
              const customHex = colorHexForPreset(cfg.color);
              return (
                <div
                  key={row.path}
                  draggable
                  data-testid={`trace-row-${row.path}`}
                  data-radix={rowRadix}
                  data-display-mode={cfg.displayMode ?? "digital"}
                  data-color={cfg.color ?? "default"}
                  className={`trace-label-row ${row.in_cone ? "causal-sig" : ""} ${selectedSignal === row.path ? "selected-sig" : ""} ${dragOverRowPath === row.path ? "drag-over-row" : ""}`}
                  onDragStart={(e) => {
                    try {
                      e.dataTransfer.setData(DND_REORDER_MIME, row.path);
                      e.dataTransfer.effectAllowed = "move";
                    } catch {
                      // jsdom fallback
                    }
                  }}
                  onDragOver={(e) => {
                    e.preventDefault();
                    setDragOverRowPath(row.path);
                  }}
                  onDrop={(e) => {
                    e.preventDefault();
                    e.stopPropagation();
                    setDropActive(false);
                    setDragOverRowPath(null);
                    const fromPath = e.dataTransfer?.getData(DND_REORDER_MIME);
                    if (fromPath && fromPath !== row.path) {
                      onMoveSignalTo?.(fromPath, row.path);
                      return;
                    }
                    const dropped = extractDroppedSignals(e.dataTransfer);
                    if (dropped.length > 0) {
                      onAddSignals?.(dropped);
                    }
                  }}
                  onClick={() => onSelectSignal(row.path)}
                  onContextMenu={(e) => openContextMenuFor(e, row.path)}
                >
                  {row.width > 1 ? (
                    <button
                      type="button"
                      className="icon-tiny trace-expand-btn"
                      aria-label={`${isExpanded ? "Collapse" : "Expand"} bits of ${row.path}`}
                      data-testid={`expand-bus-${row.path}`}
                      title={isExpanded ? "Collapse bit sub-traces" : "Expand individual bits"}
                      onClick={(e) => {
                        e.stopPropagation();
                        onToggleExpandBus?.(row.path);
                      }}
                    >
                      {isExpanded ? "▾" : "▸"}
                    </button>
                  ) : (
                    <span className="trace-expand-spacer" />
                  )}

                  {customHex && (
                    <span
                      className="trace-color-dot"
                      style={{ backgroundColor: customHex }}
                      aria-hidden="true"
                    />
                  )}

                  <span className="trace-sig-name mono ellipsis" title={`${row.path} (right-click for options)`}>
                    {row.name}
                    {row.width > 1 && <span className="muted">[{row.width - 1}:0]</span>}
                  </span>

                  {cfg.displayMode === "analog" && (
                    <span className="trace-mode-tag mono" title="Analog Step mode">
                      ~
                    </span>
                  )}

                  <span
                    className={`trace-sig-val mono ${row.has_x_at_c1 ? "val-x" : row.has_z_at_c1 ? "val-z" : ""}`}
                    data-testid={`trace-val-${row.path}`}
                  >
                    {formatC1Value(row, rowRadix)}
                  </span>
                  <span className="trace-row-btns">
                    <button
                      type="button"
                      className="icon-tiny"
                      title="Trace driver cone"
                      onClick={(e) => {
                        e.stopPropagation();
                        onRunCone(row.path);
                      }}
                    >
                      C
                    </button>
                    <button
                      type="button"
                      className="icon-tiny"
                      title="Find X origin"
                      onClick={(e) => {
                        e.stopPropagation();
                        onRunXOrigin(row.path);
                      }}
                    >
                      X
                    </button>
                    <button
                      type="button"
                      className="icon-tiny"
                      disabled={rawIndex === 0}
                      title="Move signal up"
                      onClick={(e) => {
                        e.stopPropagation();
                        onReorderSignal(row.path, -1);
                      }}
                    >
                      ↑
                    </button>
                    <button
                      type="button"
                      className="icon-tiny"
                      disabled={rawIndex === rows.length - 1}
                      title="Move signal down"
                      onClick={(e) => {
                        e.stopPropagation();
                        onReorderSignal(row.path, 1);
                      }}
                    >
                      ↓
                    </button>
                    <button
                      type="button"
                      className="icon-tiny"
                      title="Remove signal"
                      onClick={(e) => {
                        e.stopPropagation();
                        onRemoveSignal(row.path);
                      }}
                    >
                      ×
                    </button>
                  </span>
                </div>
              );
            })
          )}
        </div>

        <div className="trace-canvas-host" ref={canvasHostRef}>
          <canvas
            ref={canvasRef}
            style={{ width: canvasW, height: totalH, display: "block" }}
            aria-label="4-state waveform canvas"
            onWheel={onWheel}
            onMouseDown={onMouseDown}
            onMouseMove={onMouseMove}
            onMouseUp={onMouseUp}
            onContextMenu={(e) => {
              const rect = e.currentTarget.getBoundingClientRect();
              const y = e.clientY - rect.top;
              const idx = Math.floor((y - RULER_H) / ROW_H);
              const drow = displayRows[idx];
              if (drow && drow.kind === "signal") {
                openContextMenuFor(e, drow.row.path);
              }
            }}
            onMouseLeave={() => {
              dragRef.current = null;
            }}
          />
        </div>
      </div>

      {/* Floating Right-Click Trace Context Menu */}
      {contextMenu && ctxRow && (
        <div
          className="trace-context-menu"
          role="menu"
          aria-label={`Trace options for ${ctxRow.path}`}
          data-testid="trace-context-menu"
          style={{ left: contextMenu.x, top: contextMenu.y }}
        >
          <div className="ctx-menu-head mono small ellipsis">{ctxRow.path}</div>

          <div className="ctx-section">
            <span className="ctx-label muted small">Radix</span>
            <div className="ctx-pill-row">
              {(["hex", "dec", "bin", "signed", "ascii"] as Radix[]).map((r) => (
                <button
                  key={r}
                  type="button"
                  role="menuitem"
                  className={`ctx-pill mono ${(ctxCfg.radix ?? radix) === r ? "on" : ""}`}
                  data-testid={`ctx-radix-${r}`}
                  onClick={() => {
                    onSetSignalConfig?.(ctxRow.path, { radix: r });
                    setContextMenu(null);
                  }}
                >
                  {r === "ascii" ? "ASCII" : r.charAt(0).toUpperCase() + r.slice(1)}
                </button>
              ))}
            </div>
          </div>

          <div className="ctx-section">
            <span className="ctx-label muted small">Color</span>
            <div className="ctx-color-row">
              {TRACE_COLOR_PRESETS.map((c) => (
                <button
                  key={c.id}
                  type="button"
                  role="menuitem"
                  aria-label={`Color ${c.label}`}
                  data-testid={`ctx-color-${c.id}`}
                  title={c.label}
                  className={`ctx-swatch ${(ctxCfg.color ?? "default") === c.id ? "on" : ""}`}
                  style={{ backgroundColor: c.hex ?? "var(--surface-2)" }}
                  onClick={() => {
                    onSetSignalConfig?.(ctxRow.path, { color: c.id });
                    setContextMenu(null);
                  }}
                />
              ))}
            </div>
          </div>

          <div className="ctx-section">
            <span className="ctx-label muted small">Display Mode</span>
            <div className="ctx-pill-row">
              <button
                type="button"
                role="menuitem"
                className={`ctx-pill ${(ctxCfg.displayMode ?? "digital") === "digital" ? "on" : ""}`}
                data-testid="ctx-mode-digital"
                onClick={() => {
                  onSetSignalConfig?.(ctxRow.path, { displayMode: "digital" });
                  setContextMenu(null);
                }}
              >
                Digital
              </button>
              <button
                type="button"
                role="menuitem"
                className={`ctx-pill ${ctxCfg.displayMode === "analog" ? "on" : ""}`}
                data-testid="ctx-mode-analog"
                onClick={() => {
                  onSetSignalConfig?.(ctxRow.path, { displayMode: "analog" });
                  setContextMenu(null);
                }}
              >
                Analog Step
              </button>
            </div>
          </div>

          <div className="menu-sep" role="separator" />

          <button
            type="button"
            role="menuitem"
            className="menu-item"
            data-testid="ctx-action-cone"
            onClick={() => {
              onRunCone(ctxRow.path);
              setContextMenu(null);
            }}
          >
            Causal Cone
          </button>
          <button
            type="button"
            role="menuitem"
            className="menu-item"
            data-testid="ctx-action-xorigin"
            onClick={() => {
              onRunXOrigin(ctxRow.path);
              setContextMenu(null);
            }}
          >
            Find X-Origin
          </button>
          <button
            type="button"
            role="menuitem"
            className="menu-item"
            data-testid="ctx-action-force"
            onClick={() => {
              onOpenForce?.(ctxRow.path);
              setContextMenu(null);
            }}
          >
            Force / Release Signal
          </button>

          <div className="menu-sep" role="separator" />

          <div className="ctx-section">
            <span className="ctx-label muted small">Move to Group</span>
            <div className="ctx-pill-row">
              <button
                type="button"
                role="menuitem"
                className={`ctx-pill ${!ctxCfg.groupId ? "on" : ""}`}
                data-testid="ctx-group-none"
                onClick={() => {
                  onAssignSignalGroup?.(ctxRow.path, null);
                  setContextMenu(null);
                }}
              >
                Ungrouped
              </button>
              {traceGroups.map((g) => (
                <button
                  key={g.id}
                  type="button"
                  role="menuitem"
                  className={`ctx-pill ${ctxCfg.groupId === g.id ? "on" : ""}`}
                  data-testid={`ctx-group-${g.id}`}
                  onClick={() => {
                    onAssignSignalGroup?.(ctxRow.path, g.id);
                    setContextMenu(null);
                  }}
                >
                  {g.name}
                </button>
              ))}
              <button
                type="button"
                role="menuitem"
                className="ctx-pill"
                data-testid="ctx-group-new"
                onClick={() => {
                  if (onCreateGroup) {
                    const gid = onCreateGroup(`Group ${traceGroups.length + 1}`, ctxRow.path);
                    onAssignSignalGroup?.(ctxRow.path, gid);
                  }
                  setContextMenu(null);
                }}
              >
                + New Group
              </button>
            </div>
          </div>

          <div className="menu-sep" role="separator" />

          <button
            type="button"
            role="menuitem"
            className="menu-item ctx-danger"
            data-testid="ctx-action-remove"
            onClick={() => {
              onRemoveSignal(ctxRow.path);
              setContextMenu(null);
            }}
          >
            Remove Trace
          </button>
        </div>
      )}

      <div className="trace-footer small muted mono">
        <span>
          Window [{tStart}, {tEnd}] / {endMax} ticks
        </span>
        <span className="spacer" />
        <span>Drag Explorer→Wave · Right-click trace · Scroll: zoom · Click: C1 · Shift+Click: C2</span>
      </div>
    </div>
  );
}
