// HiDPI 2D Canvas Renderer for svWave 4-State + Analog Waveforms.

import { readWaveformPalette, type ThemeId } from "../themes";
import type {
  AssertionSummary,
  DiffMismatchSpan,
  PowerDomainSummary,
  PowerReportPayload,
  Radix,
  RefClockConfig,
  SignalTraceRow,
  TraceDisplayMode,
  TraceGroup,
  TraceSignalConfig,
  UiAnnotation,
  WaveMarker,
  WaveRelation,
  WaveTimeFold,
} from "../types";
import { decodeSegmentWithPlugin } from "./decoders";
import {
  createTimelineProjection,
  extractClockEdges,
  paintRefClockOverlay,
  paintTimeFoldsOverlay,
  paintWaveRelationsOverlay,
} from "./diagramOverlays";
import {
  colorHexForPreset,
  computeAnalogScale,
  formatSegValue,
  parseAnalogNumber,
  rowHeightPx,
} from "./formatters";
import { markerHex } from "./markers";
import {
  formatTimeWithUnit,
  niceTimescaleTickStep,
  type TimescaleMeta,
} from "./timescale";
import { createValidatingContext, recordCanvasRenderMeta } from "./validatingCanvasProxy";

/** Pixel height of the top waveform time ruler. */
export const RULER_H = 26;
/** Pixel height of a signal group header row. */
export const GROUP_ROW_H = 26;
/** Pixel height of an expanded single-bit sub-row. */
export const BIT_ROW_H = 22;
const HEX_BEVEL = 5;

/** Discriminated union representing a laid-out group, signal, or bit row in `svWave`. */
export type DisplayRow =
  | {
      kind: "group";
      group: TraceGroup;
      memberCount: number;
      depth?: number;
      height: number;
      y: number;
    }
  | {
      kind: "signal";
      row: SignalTraceRow;
      cfg: TraceSignalConfig;
      isExpanded: boolean;
      rawIndex: number;
      depth?: number;
      height: number;
      y: number;
    }
  | {
      kind: "bit";
      parentPath: string;
      bitIndex: number;
      row: SignalTraceRow;
      cfg: TraceSignalConfig;
      depth?: number;
      height: number;
      y: number;
    };

/** Laid-out display row array together with the total vertical content height in pixels. */
export interface RowLayoutResult {
  rows: DisplayRow[];
  totalHeight: number;
}

/** Returns the pixel row height for a group header, bit sub-trace, or configured signal row. */
export function rowHeightForDisplayKind(
  kind: "group" | "signal" | "bit",
  cfg?: TraceSignalConfig,
): number {
  if (kind === "group") return GROUP_ROW_H;
  if (kind === "bit") return BIT_ROW_H;
  return rowHeightPx(cfg?.rowHeight);
}

/** Finds the DisplayRow covering canvas Y coordinate `y` (returns null in ruler or below rows). */
export function findDisplayRowAtY(rows: readonly DisplayRow[], y: number): DisplayRow | null {
  if (y < RULER_H) return null;
  for (const r of rows) {
    if (y >= r.y && y < r.y + r.height) {
      return r;
    }
  }
  return null;
}

/** Hover crosshair and magnetic-edge snap indicator painted over the waveform canvas. */
export interface HoverSnapIndicator {
  time: number;
  snappedToEdge: boolean;
  rowY: number | null;
  rowH: number | null;
}

/** Complete input bundle passed to {@link renderWaveformCanvas}. */
export interface RenderWaveformParams {
  canvas: HTMLCanvasElement;
  canvasW: number;
  totalH: number;
  scrollTop?: number;
  viewportH?: number;
  displayRows: readonly DisplayRow[];
  annotations: readonly UiAnnotation[];
  markers: readonly WaveMarker[];
  assertions?: readonly AssertionSummary[];
  powerReport?: PowerReportPayload | null;
  diffSpans?: readonly DiffMismatchSpan[];
  showSvaOverlay?: boolean;
  showUpfOverlay?: boolean;
  showDiffOverlay?: boolean;
  relations?: readonly WaveRelation[];
  timeFolds?: readonly WaveTimeFold[];
  refClock?: RefClockConfig | null;
  pendingRelationAnchor?: { signal: string; time: number } | null;
  tStart: number;
  tEnd: number;
  c1: number | null;
  c2: number | null;
  radix: Radix;
  theme: ThemeId;
  timescale: TimescaleMeta;
  hover: HoverSnapIndicator | null;
}

function matchPowerDomain(
  signalPath: string,
  domains: readonly PowerDomainSummary[],
): PowerDomainSummary | null {
  let best: PowerDomainSummary | null = null;
  let bestLen = -1;
  for (const d of domains) {
    const scope = (d.scope ?? "").trim();
    if (!scope) continue;
    const isMatch =
      scope === "*" ||
      signalPath === scope ||
      signalPath.startsWith(`${scope}.`) ||
      signalPath.startsWith(`${scope}/`);
    if (isMatch && scope.length > bestLen) {
      best = d;
      bestLen = scope.length;
    }
  }
  return best;
}

interface PowerBandSpan {
  t0: number;
  t1: number;
  state: string;
}

function buildPowerSpans(
  domain: PowerDomainSummary,
  powerReport: PowerReportPayload,
  safeStart: number,
  safeEnd: number,
): PowerBandSpan[] {
  const transitions = [...(powerReport.transitions ?? [])]
    .filter((tr) => Number.isFinite(tr.time))
    .sort((a, b) => a.time - b.time);

  if (transitions.length === 0) {
    return [{ t0: safeStart, t1: safeEnd, state: (domain.state || "ON").toUpperCase() }];
  }

  const spans: PowerBandSpan[] = [];
  let curState = (transitions[0].from_state || domain.state || "ON").toUpperCase();
  let curT = safeStart;

  for (const tr of transitions) {
    if (tr.time <= safeStart) {
      curState = (tr.to_state || curState).toUpperCase();
      continue;
    }
    if (tr.time >= safeEnd) {
      break;
    }
    if (tr.time > curT) {
      spans.push({ t0: curT, t1: tr.time, state: curState });
      curT = tr.time;
    }
    curState = (tr.to_state || curState).toUpperCase();
  }
  if (curT < safeEnd) {
    spans.push({ t0: curT, t1: safeEnd, state: curState });
  }
  return spans;
}

function formatAxisVal(v: number): string {
  if (!Number.isFinite(v)) return "0";
  const abs = Math.abs(v);
  if (abs >= 1e4 || (abs > 0 && abs < 1e-3)) {
    return v.toExponential(2);
  }
  return Number.isInteger(v) ? String(v) : String(Number(v.toFixed(3)));
}

function paintPowerBandForRow(
  ctx: CanvasRenderingContext2D,
  domain: PowerDomainSummary,
  powerReport: PowerReportPayload,
  y0: number,
  rowH: number,
  safeStart: number,
  safeEnd: number,
  safeW: number,
  timeToX: (t: number) => number,
): void {
  const spans = buildPowerSpans(domain, powerReport, safeStart, safeEnd);
  for (const sp of spans) {
    const st = sp.state;
    if (st === "ON" || st === "FULL_ON" || st === "ACTIVE") continue;
    const x1 = Math.max(0, Math.min(safeW, timeToX(sp.t0)));
    const x2 = Math.max(0, Math.min(safeW, timeToX(sp.t1)));
    const w = x2 - x1;
    if (!Number.isFinite(w) || w <= 0.5) continue;

    const isOff = st.includes("OFF") || st.includes("CORRUPT") || st.includes("SHUT");
    const isIso = st.includes("ISO");
    const fill = isOff
      ? "rgba(220, 38, 38, 0.11)"
      : isIso
        ? "rgba(217, 119, 6, 0.11)"
        : "rgba(37, 99, 235, 0.11)";
    const accent = isOff ? "#dc2626" : isIso ? "#d97706" : "#2563eb";
    const tag = isOff ? "OFF" : isIso ? "ISO" : "RET";

    ctx.save();
    ctx.fillStyle = fill;
    ctx.fillRect(x1, y0, w, rowH);

    // Subtle diagonal hatch for powered-off domain bands
    if (isOff) {
      ctx.beginPath();
      ctx.rect(x1, y0, w, rowH);
      ctx.clip();
      ctx.strokeStyle = "rgba(220, 38, 38, 0.22)";
      ctx.lineWidth = 0.85;
      for (let hx = x1 - rowH; hx < x2 + rowH; hx += 9) {
        ctx.beginPath();
        ctx.moveTo(hx, y0 + rowH);
        ctx.lineTo(hx + rowH, y0);
        ctx.stroke();
      }
    }
    ctx.restore();

    ctx.save();
    ctx.fillStyle = accent;
    ctx.fillRect(x1, y0, w, 1.5);
    if (w >= 44 && rowH >= 20) {
      ctx.font = '600 8.5px "IBM Plex Mono", ui-monospace, monospace';
      ctx.textAlign = "right";
      ctx.textBaseline = "top";
      ctx.fillStyle = accent;
      ctx.fillText(`${domain.name}:${tag}`, x2 - 4, y0 + 2.5);
    }
    ctx.restore();
  }
}

/**
 * Paints the complete HiDPI 2D `svWave` canvas including ruler, grid, 4-state
 * digital/analog traces, UPF/SVA/diff overlays, markers, relations, and cursors.
 */
export function renderWaveformCanvas({
  canvas,
  canvasW,
  totalH,
  scrollTop = 0,
  viewportH = 0,
  displayRows,
  annotations,
  markers,
  assertions = [],
  powerReport = null,
  diffSpans = [],
  showSvaOverlay = true,
  showUpfOverlay = true,
  showDiffOverlay = true,
  relations = [],
  timeFolds = [],
  refClock = null,
  pendingRelationAnchor = null,
  tStart,
  tEnd,
  c1,
  c2,
  radix,
  theme,
  timescale,
  hover,
}: RenderWaveformParams): void {
  const rawCtx = canvas.getContext("2d");
  if (!rawCtx) return;

  const contentH = Number.isFinite(totalH) && totalH > 0 ? totalH : RULER_H + 36;
  const hasViewport = Number.isFinite(viewportH) && viewportH > RULER_H + 16;
  const safeH = hasViewport ? Math.min(contentH, Math.ceil(viewportH)) : contentH;
  const maxScroll = Math.max(0, contentH - safeH);
  const scrollY = hasViewport ? Math.max(0, Math.min(maxScroll, Math.floor(scrollTop))) : 0;

  recordCanvasRenderMeta({
    width: canvasW,
    height: safeH,
    rowCount: displayRows.length,
    tStart,
    tEnd,
  });
  const ctx = createValidatingContext(rawCtx);

  const safeW = Number.isFinite(canvasW) && canvasW > 0 ? canvasW : 240;
  const dpr = Math.max(1, Math.min(3, window.devicePixelRatio || 1));
  canvas.width = Math.round(safeW * dpr);
  canvas.height = Math.round(safeH * dpr);
  ctx.setTransform(dpr, 0, 0, dpr, 0, 0);

  const pal = readWaveformPalette(theme);
  const safeStart = Number.isFinite(tStart) ? tStart : 0;
  const safeEnd = Number.isFinite(tEnd) && tEnd > safeStart ? tEnd : safeStart + 1;
  const projection = createTimelineProjection(safeStart, safeEnd, safeW, timeFolds);
  const span = Math.max(1e-9, projection.effectiveSpan);
  const timeToX = projection.timeToX;

  // Background + Ruler
  ctx.fillStyle = pal.bg;
  ctx.fillRect(0, 0, safeW, safeH);
  ctx.fillStyle = pal.rulerBg;
  ctx.fillRect(0, 0, safeW, RULER_H);
  ctx.strokeStyle = pal.border;
  ctx.lineWidth = 1;
  ctx.beginPath();
  ctx.moveTo(0, RULER_H + 0.5);
  ctx.lineTo(safeW, RULER_H + 0.5);
  ctx.stroke();

  // SV Timescale Ruler Ticks
  const step = Math.max(1e-9, niceTimescaleTickStep(span, safeW, timescale.time_precision_step));
  const firstTick = Math.ceil(safeStart / step) * step;
  ctx.font = '10.5px "IBM Plex Mono", ui-monospace, SFMono-Regular, Menlo, monospace';
  ctx.textBaseline = "middle";
  for (let t = firstTick; t <= safeEnd; t += step) {
    const x = Math.round(timeToX(t)) + 0.5;
    ctx.save();
    ctx.globalAlpha = 0.65;
    ctx.strokeStyle = pal.grid;
    ctx.setLineDash([2, 3]);
    ctx.lineWidth = 1;
    ctx.beginPath();
    ctx.moveTo(x, RULER_H);
    ctx.lineTo(x, safeH);
    ctx.stroke();
    ctx.restore();

    ctx.strokeStyle = pal.muted;
    ctx.beginPath();
    ctx.moveTo(x, RULER_H - 5);
    ctx.lineTo(x, RULER_H);
    ctx.stroke();

    ctx.fillStyle = pal.muted;
    ctx.fillText(formatTimeWithUnit(t, timescale), x + 3, RULER_H / 2);
  }

  // Signal Lanes (virtualized to the visible viewport band [RULER_H, safeH] shifted by -scrollY)
  ctx.save();
  if (typeof ctx.clip === "function") {
    ctx.beginPath();
    ctx.rect(0, RULER_H, safeW, Math.max(0, safeH - RULER_H));
    ctx.clip();
  }
  displayRows.forEach((drow, idx) => {
    const y0 = drow.y - scrollY;
    const rowH = drow.height;
    if (y0 + rowH < RULER_H || y0 > safeH) {
      return;
    }
    const padY = rowH <= 22 ? 3 : 4;
    const top = y0 + padY;
    const bot = y0 + rowH - padY;
    const mid = (top + bot) / 2;

    if (drow.kind === "group") {
      ctx.fillStyle = pal.groupBg ?? pal.rulerBg;
      ctx.fillRect(0, y0, canvasW, rowH);
      ctx.fillStyle = pal.groupAccent ?? pal.annWarn;
      ctx.fillRect(0, y0, 3, rowH);
      ctx.strokeStyle = pal.border;
      ctx.lineWidth = 1;
      ctx.beginPath();
      ctx.moveTo(0, y0 + rowH + 0.5);
      ctx.lineTo(canvasW, y0 + rowH + 0.5);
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
      ctx.fillRect(0, y0, safeW, rowH);
    } else if (idx % 2 === 1) {
      ctx.fillStyle = pal.rowAlt;
      ctx.fillRect(0, y0, safeW, rowH);
    }

    // UPF 3.1 Power-Domain Track Shading Band (ON / ISOLATED / RETENTION / OFF hatch)
    if (showUpfOverlay && powerReport && powerReport.domains.length > 0) {
      const dom = matchPowerDomain(row.path, powerReport.domains);
      if (dom) {
        paintPowerBandForRow(ctx, dom, powerReport, y0, rowH, safeStart, safeEnd, safeW, timeToX);
      }
    }

    ctx.strokeStyle = pal.grid;
    ctx.lineWidth = 1;
    ctx.beginPath();
    ctx.moveTo(0, y0 + rowH + 0.5);
    ctx.lineTo(canvasW, y0 + rowH + 0.5);
    ctx.stroke();

    // Analog Step or Analog Linear mode
    if ((displayMode === "analog" || displayMode === "analog_linear") && row.width > 1) {
      const signed = rowRadix === "signed" || row.signed;
      const { minVal, maxVal, span: vSpan } = computeAnalogScale(row.segments, signed);
      const strokeColor = customHex ?? pal.busStroke;

      // Subtle min/max guide lines
      ctx.save();
      ctx.strokeStyle = pal.grid;
      ctx.setLineDash([2, 3]);
      ctx.lineWidth = 0.75;
      ctx.beginPath();
      ctx.moveTo(0, top + 0.5);
      ctx.lineTo(canvasW, top + 0.5);
      ctx.moveTo(0, bot - 0.5);
      ctx.lineTo(canvasW, bot - 0.5);
      ctx.stroke();
      ctx.restore();

      const valToY = (n: number) => {
        const norm = Math.max(0, Math.min(1, (n - minVal) / vSpan));
        return bot - norm * (bot - top);
      };

      if (displayMode === "analog_linear") {
        // Linear interpolation connecting segment start values
        const pts: { x1: number; x2: number; y: number | null; segHasZ: boolean }[] = [];
        for (const seg of row.segments) {
          const x1 = Math.max(0, timeToX(seg.t_start));
          const x2 = Math.min(canvasW, timeToX(seg.t_end));
          if (x2 <= x1 + 0.25) continue;
          const n = parseAnalogNumber(seg, signed);
          pts.push({ x1, x2, y: n === null ? null : valToY(n), segHasZ: seg.has_z });
        }

        // Draw X/Z spans first
        for (const pt of pts) {
          if (pt.y === null) {
            ctx.fillStyle = pt.segHasZ ? pal.zFill : pal.xFill;
            ctx.fillRect(pt.x1, top, pt.x2 - pt.x1, bot - top);
            ctx.strokeStyle = pt.segHasZ ? pal.z : pal.x;
            ctx.lineWidth = 1.1;
            ctx.strokeRect(pt.x1, top, pt.x2 - pt.x1, bot - top);
          }
        }

        // Continuous linear path with fill under curve
        ctx.strokeStyle = strokeColor;
        ctx.lineWidth = 1.75;
        let runStart: { x: number; y: number } | null = null;
        let prevPt: { x: number; y: number } | null = null;
        const flushRun = (poly: { x: number; y: number }[]) => {
          if (poly.length === 0) return;
          ctx.save();
          ctx.fillStyle = pal.busFill;
          ctx.beginPath();
          ctx.moveTo(poly[0].x, bot);
          for (const p of poly) ctx.lineTo(p.x, p.y);
          ctx.lineTo(poly[poly.length - 1].x, bot);
          ctx.closePath();
          ctx.fill();
          ctx.restore();

          ctx.beginPath();
          ctx.moveTo(poly[0].x, poly[0].y);
          for (let i = 1; i < poly.length; i++) ctx.lineTo(poly[i].x, poly[i].y);
          ctx.stroke();
        };

        let poly: { x: number; y: number }[] = [];
        for (let i = 0; i < pts.length; i++) {
          const pt = pts[i];
          if (pt.y === null) {
            flushRun(poly);
            poly = [];
            runStart = null;
            prevPt = null;
            continue;
          }
          if (!runStart) {
            runStart = { x: pt.x1, y: pt.y };
            poly.push(runStart);
          } else {
            poly.push({ x: pt.x1, y: pt.y });
          }
          prevPt = { x: pt.x2, y: pt.y };
          if (i === pts.length - 1 || pts[i + 1].y === null) {
            poly.push(prevPt);
          }
        }
        flushRun(poly);
      } else {
        // Stepped analog plot
        let prevY: number | null = null;
        for (const seg of row.segments) {
          const x1 = Math.max(0, timeToX(seg.t_start));
          const x2 = Math.min(canvasW, timeToX(seg.t_end));
          if (x2 <= x1 + 0.25) continue;
          const n = parseAnalogNumber(seg, signed);
          if (n === null) {
            ctx.fillStyle = seg.has_z ? pal.zFill : pal.xFill;
            ctx.fillRect(x1, top, x2 - x1, bot - top);
            ctx.strokeStyle = seg.has_z ? pal.z : pal.x;
            ctx.lineWidth = 1.2;
            ctx.strokeRect(x1, top, x2 - x1, bot - top);
            prevY = mid;
          } else {
            const y = valToY(n);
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
      }

      // Compact min/max scale labels on right edge when lane is tall enough
      if (rowH >= 28 && canvasW > 120) {
        ctx.save();
        ctx.font = '9px "IBM Plex Mono", ui-monospace, monospace';
        ctx.fillStyle = pal.muted;
        ctx.textAlign = "right";
        ctx.fillText(formatAxisVal(maxVal), canvasW - 4, top + 4);
        ctx.fillText(formatAxisVal(minVal), canvasW - 4, bot - 3);
        ctx.restore();
      }
      return;
    }

    // Digital rendering (1-bit scalar or multi-bit hexagonal bus)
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
          ctx.globalAlpha = 0.35;
          ctx.strokeStyle = pal.x;
          ctx.lineWidth = 0.85;
          for (let hx = x1 - (bot - top); hx < x2 + (bot - top); hx += 8) {
            ctx.beginPath();
            ctx.moveTo(hx, bot);
            ctx.lineTo(hx + (bot - top), top);
            ctx.stroke();
          }
          ctx.restore();
          ctx.strokeStyle = pal.x;
          ctx.lineWidth = 1.25;
          ctx.strokeRect(x1, top, x2 - x1, bot - top);
          prevY = mid;
        } else if (seg.has_z || seg.bit4 === "Z") {
          ctx.fillStyle = pal.zFill;
          ctx.fillRect(x1, mid - 2.5, x2 - x1, 5);
          ctx.strokeStyle = pal.z;
          ctx.lineWidth = 1.5;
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
          const slant = prevY !== null && prevY !== y && x2 - x1 > 4 ? 1.5 : 0;
          ctx.strokeStyle = customHex ?? (isOne ? pal.one : pal.zero);
          ctx.lineWidth = 1.5;
          ctx.beginPath();
          if (prevY !== null && prevY !== y) {
            ctx.moveTo(x1, prevY);
            ctx.lineTo(x1 + slant, y);
          } else {
            ctx.moveTo(x1, y);
          }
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
          // High-contrast X bus: crisp soft red fill + solid red border, no dense hatching obscuring hex text.
          ctx.fillStyle = pal.xFill;
          ctx.fill();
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
        ctx.lineWidth = 1.2;
        ctx.stroke();

        if (w > 26) {
          const decoded = decodeSegmentWithPlugin(cfg.decoder, seg, row.width);
          const label = decoded ? decoded.text : formatSegValue(seg, row.width, rowRadix);
          ctx.fillStyle = seg.has_x
            ? pal.x
            : seg.has_z
              ? pal.z
              : (decoded?.color ?? pal.text);
          ctx.save();
          ctx.beginPath();
          ctx.rect(x1 + bevel + 2, top, Math.max(0, w - bevel * 2 - 4), bot - top);
          ctx.clip();
          ctx.fillText(label, x1 + bevel + 4, mid + 0.5);
          ctx.restore();
        }
      }
    }

    // svDiff Golden-vs-Actual Red Mismatch Spans Overlay
    if (showDiffOverlay && diffSpans.length > 0) {
      for (const sp of diffSpans) {
        if (sp.signal !== row.path) continue;
        if (sp.t_end < safeStart || sp.t_start > safeEnd) continue;
        const dx1 = Math.max(0, Math.min(safeW, timeToX(sp.t_start)));
        const dx2 = Math.max(dx1 + 3, Math.min(safeW, timeToX(sp.t_end)));
        const dw = dx2 - dx1;
        if (!Number.isFinite(dw) || dw <= 0.5) continue;
        ctx.save();
        ctx.fillStyle = "rgba(239, 68, 68, 0.18)";
        ctx.fillRect(dx1, y0 + 1, dw, Math.max(2, rowH - 2));
        ctx.strokeStyle = "#ef4444";
        ctx.lineWidth = 1.5;
        ctx.strokeRect(dx1 + 0.5, y0 + 1.5, Math.max(1, dw - 1), Math.max(1, rowH - 3));
        if (dw >= 18 && rowH >= 18) {
          ctx.font = '700 9px "IBM Plex Mono", ui-monospace, monospace';
          ctx.fillStyle = "#ef4444";
          ctx.textAlign = "right";
          ctx.textBaseline = "top";
          ctx.fillText("≠", dx2 - 3, y0 + 2);
        }
        ctx.restore();
      }
    }
  });
  ctx.restore();

  // Timeline Annotations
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
    ctx.lineTo(x, safeH);
    ctx.stroke();
    ctx.restore();
  }

  // Named Markers (vertical dashed lines across all lanes)
  for (const m of markers) {
    if (m.time < safeStart || m.time > safeEnd) continue;
    const x = Math.round(timeToX(m.time)) + 0.5;
    const col = markerHex(m.color);
    ctx.save();
    ctx.strokeStyle = col;
    ctx.setLineDash([4, 3]);
    ctx.lineWidth = 1.4;
    ctx.beginPath();
    ctx.moveTo(x, RULER_H);
    ctx.lineTo(x, safeH);
    ctx.stroke();
    ctx.restore();
  }

  // Native SVA Assertion Timeline Glyphs (PASS / FAIL / VACUOUS / COVERED)
  if (showSvaOverlay && assertions.length > 0) {
    let lastLabelRightX = -Infinity;
    for (const item of assertions) {
      const ts = item.status === "FAIL" ? item.first_fail_time : item.first_hit_time;
      if (ts === null || ts === undefined || !Number.isFinite(ts)) continue;
      if (ts < safeStart || ts > safeEnd) continue;
      const x = Math.round(timeToX(ts)) + 0.5;
      if (!Number.isFinite(x)) continue;

      const isFail = item.status === "FAIL";
      const isVacuous = item.status === "VACUOUS";
      const isDisabled = item.status === "DISABLED";
      const col = isFail
        ? pal.annErr
        : isVacuous
          ? pal.annWarn
          : isDisabled
            ? pal.muted
            : "#10b981";

      ctx.save();
      ctx.strokeStyle = col;
      ctx.globalAlpha = isFail ? 0.72 : 0.42;
      ctx.setLineDash(isFail ? [3, 2] : [2, 4]);
      ctx.lineWidth = isFail ? 1.4 : 1;
      ctx.beginPath();
      ctx.moveTo(x, RULER_H);
      ctx.lineTo(x, safeH);
      ctx.stroke();

      // Ruler glyph diamond at bottom edge of ruler
      const cy = RULER_H - 6.5;
      ctx.globalAlpha = 1;
      ctx.setLineDash([]);
      ctx.fillStyle = col;
      ctx.beginPath();
      ctx.moveTo(x, cy - 4.5);
      ctx.lineTo(x + 4.5, cy);
      ctx.lineTo(x, cy + 4.5);
      ctx.lineTo(x - 4.5, cy);
      ctx.closePath();
      ctx.fill();

      const badge = (isFail ? `✕ ${item.label}` : isVacuous ? `◇ ${item.label}` : `✓ ${item.label}`).slice(0, 18);
      if (x + 7 > lastLabelRightX + 6 && x + 8 < safeW - 24) {
        ctx.font = '600 9px "IBM Plex Mono", ui-monospace, monospace';
        ctx.textAlign = "left";
        ctx.textBaseline = "middle";
        ctx.fillStyle = col;
        ctx.fillText(badge, x + 7, cy);
        lastLabelRightX = x + 7 + badge.length * 5.6;
      }
      ctx.restore();
    }
  }

  // Hover Snap Hairline & Edge Diamond
  if (hover && hover.time >= tStart && hover.time <= tEnd) {
    const hx = Math.round(timeToX(hover.time)) + 0.5;
    ctx.save();
    ctx.strokeStyle = hover.snappedToEdge ? pal.c1 : pal.muted;
    ctx.globalAlpha = hover.snappedToEdge ? 0.8 : 0.45;
    ctx.setLineDash([2, 2]);
    ctx.lineWidth = 1;
    ctx.beginPath();
    ctx.moveTo(hx, RULER_H);
    ctx.lineTo(hx, safeH);
    ctx.stroke();
    if (hover.snappedToEdge && hover.rowY !== null && hover.rowH !== null) {
      const cy = hover.rowY - scrollY + hover.rowH / 2;
      if (cy >= RULER_H && cy <= safeH) {
        ctx.globalAlpha = 1;
        ctx.setLineDash([]);
        ctx.fillStyle = pal.c1;
        ctx.beginPath();
        ctx.moveTo(hx, cy - 4);
        ctx.lineTo(hx + 4, cy);
        ctx.lineTo(hx, cy + 4);
        ctx.lineTo(hx - 4, cy);
        ctx.closePath();
        ctx.fill();
      }
    }
    ctx.restore();
  }

  // Secondary Cursor C2
  if (c2 !== null && c2 >= tStart && c2 <= tEnd) {
    const x = Math.round(timeToX(c2)) + 0.5;
    ctx.save();
    ctx.strokeStyle = pal.c2;
    ctx.setLineDash([5, 3]);
    ctx.lineWidth = 1.5;
    ctx.beginPath();
    ctx.moveTo(x, 0);
    ctx.lineTo(x, safeH);
    ctx.stroke();
    ctx.restore();
  }

  // Primary Cursor C1
  if (c1 !== null && c1 >= tStart && c1 <= tEnd) {
    const x = Math.round(timeToX(c1)) + 0.5;
    ctx.strokeStyle = pal.c1;
    ctx.lineWidth = 1.75;
    ctx.beginPath();
    ctx.moveTo(x, 0);
    ctx.lineTo(x, safeH);
    ctx.stroke();
  }

  // Timing Diagram Overlays:
  // 1) Dead-Zone Time Folding (`≈` vertical break slashes)
  if (projection.visibleFolds.length > 0) {
    paintTimeFoldsOverlay({
      ctx,
      visibleFolds: projection.visibleFolds,
      rulerH: RULER_H,
      safeH,
      timescale,
      pal,
    });
  }

  // 2) Reference Clock (`▲`/`▼` edge arrowheads + Tock cycle-index ruler `#0, #1, ...`)
  const refClockDisplayRow = refClock
    ? displayRows.find(
        (d): d is Extract<DisplayRow, { kind: "signal" }> =>
          d.kind === "signal" && d.row.path === refClock.signal,
      )
    : undefined;
  const clockEdges = refClock
    ? extractClockEdges(refClockDisplayRow?.row, refClock.edge ?? "posedge")
    : [];
  if (refClock && clockEdges.length > 0) {
    paintRefClockOverlay({
      ctx,
      refClock,
      clockRow: refClockDisplayRow?.row,
      clockDisplayRow: refClockDisplayRow,
      clockEdges,
      tStart: safeStart,
      tEnd: safeEnd,
      rulerH: RULER_H,
      safeW,
      safeH,
      scrollY,
      timeToX,
      pal,
    });
  }

  // 3) Auto-Causal & Manual Signal-to-Signal Relation Arrows (`~>`, `-|>`, `->`, `<->`)
  if (relations.length > 0 || pendingRelationAnchor) {
    paintWaveRelationsOverlay({
      ctx,
      relations,
      displayRows,
      tStart: safeStart,
      tEnd: safeEnd,
      safeW,
      safeH,
      rulerH: RULER_H,
      scrollY,
      timeToX,
      timescale,
      clockEdges,
      pal,
      pendingAnchor: pendingRelationAnchor,
    });
  }
}
