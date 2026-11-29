// HiDPI 2D Canvas Renderer for VCS / Verdi-Grade 4-State + Analog Waveforms.

import { readWaveformPalette, type ThemeId } from "../themes";
import type {
  Radix,
  SignalTraceRow,
  TraceDisplayMode,
  TraceGroup,
  TraceSignalConfig,
  UiAnnotation,
  WaveMarker,
} from "../types";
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

export const RULER_H = 26;
export const GROUP_ROW_H = 26;
export const BIT_ROW_H = 22;
const HEX_BEVEL = 5;

export type DisplayRow =
  | { kind: "group"; group: TraceGroup; memberCount: number; height: number; y: number }
  | {
      kind: "signal";
      row: SignalTraceRow;
      cfg: TraceSignalConfig;
      isExpanded: boolean;
      rawIndex: number;
      height: number;
      y: number;
    }
  | {
      kind: "bit";
      parentPath: string;
      bitIndex: number;
      row: SignalTraceRow;
      cfg: TraceSignalConfig;
      height: number;
      y: number;
    };

export interface RowLayoutResult {
  rows: DisplayRow[];
  totalHeight: number;
}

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

export interface HoverSnapIndicator {
  time: number;
  snappedToEdge: boolean;
  rowY: number | null;
  rowH: number | null;
}

export interface RenderWaveformParams {
  canvas: HTMLCanvasElement;
  canvasW: number;
  totalH: number;
  displayRows: readonly DisplayRow[];
  annotations: readonly UiAnnotation[];
  markers: readonly WaveMarker[];
  tStart: number;
  tEnd: number;
  c1: number | null;
  c2: number | null;
  radix: Radix;
  theme: ThemeId;
  timescale: TimescaleMeta;
  hover: HoverSnapIndicator | null;
}

export function renderWaveformCanvas({
  canvas,
  canvasW,
  totalH,
  displayRows,
  annotations,
  markers,
  tStart,
  tEnd,
  c1,
  c2,
  radix,
  theme,
  timescale,
  hover,
}: RenderWaveformParams): void {
  const ctx = canvas.getContext("2d");
  if (!ctx) return;

  const dpr = Math.max(1, Math.min(3, window.devicePixelRatio || 1));
  canvas.width = Math.round(canvasW * dpr);
  canvas.height = Math.round(totalH * dpr);
  ctx.setTransform(dpr, 0, 0, dpr, 0, 0);

  const pal = readWaveformPalette(theme);
  const span = Math.max(1, tEnd - tStart);
  const timeToX = (t: number) => ((t - tStart) / span) * canvasW;

  // Background + Ruler
  ctx.fillStyle = pal.bg;
  ctx.fillRect(0, 0, canvasW, totalH);
  ctx.fillStyle = pal.rulerBg;
  ctx.fillRect(0, 0, canvasW, RULER_H);
  ctx.strokeStyle = pal.border;
  ctx.lineWidth = 1;
  ctx.beginPath();
  ctx.moveTo(0, RULER_H + 0.5);
  ctx.lineTo(canvasW, RULER_H + 0.5);
  ctx.stroke();

  // SV Timescale Ruler Ticks
  const step = niceTimescaleTickStep(span, canvasW, timescale.time_precision_step);
  const firstTick = Math.ceil(tStart / step) * step;
  ctx.font = '10.5px "IBM Plex Mono", ui-monospace, SFMono-Regular, Menlo, monospace';
  ctx.textBaseline = "middle";
  for (let t = firstTick; t <= tEnd; t += step) {
    const x = Math.round(timeToX(t)) + 0.5;
    ctx.strokeStyle = pal.grid;
    ctx.lineWidth = 1;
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
    ctx.fillText(formatTimeWithUnit(t, timescale), x + 3, RULER_H / 2);
  }

  // Signal Lanes
  displayRows.forEach((drow, idx) => {
    const y0 = drow.y;
    const rowH = drow.height;
    const padY = rowH <= 22 ? 3 : 4;
    const top = y0 + padY;
    const bot = y0 + rowH - padY;
    const mid = (top + bot) / 2;

    if (drow.kind === "group") {
      ctx.fillStyle = pal.rulerBg;
      ctx.fillRect(0, y0, canvasW, rowH);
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
      ctx.fillRect(0, y0, canvasW, rowH);
    } else if (idx % 2 === 1) {
      ctx.fillStyle = pal.rowAlt;
      ctx.fillRect(0, y0, canvasW, rowH);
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
        ctx.fillText(String(maxVal), canvasW - 4, top + 4);
        ctx.fillText(String(minVal), canvasW - 4, bot - 3);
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
          ctx.lineWidth = 1.4;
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
    ctx.lineTo(x, totalH);
    ctx.stroke();
    ctx.restore();
  }

  // Named Markers (vertical dashed lines across all lanes)
  for (const m of markers) {
    if (m.time < tStart || m.time > tEnd) continue;
    const x = Math.round(timeToX(m.time)) + 0.5;
    const col = markerHex(m.color);
    ctx.save();
    ctx.strokeStyle = col;
    ctx.setLineDash([4, 3]);
    ctx.lineWidth = 1.4;
    ctx.beginPath();
    ctx.moveTo(x, RULER_H);
    ctx.lineTo(x, totalH);
    ctx.stroke();
    ctx.restore();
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
    ctx.lineTo(hx, totalH);
    ctx.stroke();
    if (hover.snappedToEdge && hover.rowY !== null && hover.rowH !== null) {
      const cy = hover.rowY + hover.rowH / 2;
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
    ctx.lineTo(x, totalH);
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
    ctx.lineTo(x, totalH);
    ctx.stroke();
  }
}
