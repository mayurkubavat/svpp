// =============================================================================
// diagramOverlays.ts — Timing Diagram Overlay Engine for svWave
// =============================================================================
// Implements 4 cohesive timing-diagram visualization layers:
//   1. Auto-Drawn Causal Arrows (`deriveCausalRelations`) from `last_evidence.cone`
//      (Driver Cone / X-Origin) and `lastActiveLoads` (Fan-Out @ C1).
//   2. Interactive & Promptable Signal-to-Signal Relations (`WaveRelation`):
//      cubic spline (`~>`), orthogonal elbow (`-|>`), straight (`->`), and
//      double-ended latency span (`<->`) with centered pill labels (`Δt` + cycles).
//   3. Reference Clock (`RefClockConfig`): rising/falling edge arrowheads
//      (`▲`/`▼`) + cycle-index ruler (`#0, #1, #2...`) + cycle counting.
//   4. Dead-Zone Time Folding (`WaveTimeFold`): piecewise-linear timeline
//      projection collapsing idle windows into `≈` break glyphs.
// =============================================================================

import type {
  ActiveLoadsPayload,
  EvidencePacket,
  RefClockConfig,
  SignalTraceRow,
  WaveRelation,
  WaveRelationStyle,
  WaveTimeFold,
} from "../types";
import type { DisplayRow } from "./canvasRenderer";
import { colorHexForPreset } from "./formatters";
import type { TimescaleMeta } from "./timescale";
import { formatDeltaAndFreq } from "./timescale";
import type { WaveformPalette } from "../themes";

/** Horizontal pixel width reserved for each folded dead-zone gap on the timeline. */
export const FOLD_GAP_PX = 22;

/** Projected geometry of an active timeline fold clipped to the visible viewport. */
export interface VisibleTimeFold {
  fold: WaveTimeFold;
  t0: number;
  t1: number;
  x0: number;
  x1: number;
  dt: number;
}

/** Bidirectional piecewise-linear mapping between simulation time and canvas X pixels. */
export interface TimelineProjection {
  timeToX: (t: number) => number;
  xToTime: (x: number) => number;
  visibleFolds: VisibleTimeFold[];
  effectiveSpan: number;
}

/**
 * Normalizes and merges overlapping or unsorted folds strictly within `(tStart, tEnd)`.
 */
export function normalizeVisibleFolds(
  tStart: number,
  tEnd: number,
  folds: readonly WaveTimeFold[],
): WaveTimeFold[] {
  const safeSpan = Math.max(1e-9, tEnd - tStart);
  const clamped = folds
    .map((f) => ({
      ...f,
      tStart: Math.max(tStart, Math.min(tEnd, Math.min(f.tStart, f.tEnd))),
      tEnd: Math.max(tStart, Math.min(tEnd, Math.max(f.tStart, f.tEnd))),
    }))
    .filter((f) => f.tEnd - f.tStart > 0 && f.tEnd - f.tStart < safeSpan * 0.98)
    .sort((a, b) => a.tStart - b.tStart);

  const merged: WaveTimeFold[] = [];
  for (const f of clamped) {
    const prev = merged[merged.length - 1];
    if (prev && f.tStart <= prev.tEnd) {
      prev.tEnd = Math.max(prev.tEnd, f.tEnd);
      if (f.label && !prev.label) prev.label = f.label;
    } else {
      merged.push({ ...f });
    }
  }
  return merged;
}

/**
 * Piecewise-linear timeline projection supporting dead-zone folds.
 * Degrades to exact linear projection when `folds` is empty.
 */
export function createTimelineProjection(
  tStart: number,
  tEnd: number,
  canvasW: number,
  folds: readonly WaveTimeFold[] = [],
): TimelineProjection {
  const safeStart = Number.isFinite(tStart) ? tStart : 0;
  const safeEnd = Number.isFinite(tEnd) && tEnd > safeStart ? tEnd : safeStart + 1;
  const safeW = Number.isFinite(canvasW) && canvasW > 0 ? canvasW : 240;
  const fullSpan = Math.max(1e-9, safeEnd - safeStart);

  const active = normalizeVisibleFolds(safeStart, safeEnd, folds);
  if (active.length === 0) {
    return {
      timeToX: (t: number) => ((t - safeStart) / fullSpan) * safeW,
      xToTime: (x: number) => safeStart + (Math.max(0, Math.min(safeW, x)) / safeW) * fullSpan,
      visibleFolds: [],
      effectiveSpan: fullSpan,
    };
  }

  const totalFoldedTime = active.reduce((acc, f) => acc + (f.tEnd - f.tStart), 0);
  const unfoldedTime = Math.max(1e-9, fullSpan - totalFoldedTime);
  const gapPx = Math.min(FOLD_GAP_PX, Math.max(10, Math.floor((safeW * 0.35) / active.length)));
  const totalGapPx = gapPx * active.length;
  const usableW = Math.max(1, safeW - totalGapPx);
  const pxPerTime = usableW / unfoldedTime;

  interface Piece {
    kind: "linear" | "fold";
    t0: number;
    t1: number;
    x0: number;
    x1: number;
    fold?: WaveTimeFold;
  }

  const pieces: Piece[] = [];
  const visibleFolds: VisibleTimeFold[] = [];
  let curT = safeStart;
  let curX = 0;

  for (const f of active) {
    if (f.tStart > curT) {
      const segW = (f.tStart - curT) * pxPerTime;
      pieces.push({ kind: "linear", t0: curT, t1: f.tStart, x0: curX, x1: curX + segW });
      curX += segW;
    }
    const fx0 = curX;
    const fx1 = curX + gapPx;
    pieces.push({ kind: "fold", t0: f.tStart, t1: f.tEnd, x0: fx0, x1: fx1, fold: f });
    visibleFolds.push({ fold: f, t0: f.tStart, t1: f.tEnd, x0: fx0, x1: fx1, dt: f.tEnd - f.tStart });
    curX = fx1;
    curT = f.tEnd;
  }
  if (curT < safeEnd) {
    pieces.push({ kind: "linear", t0: curT, t1: safeEnd, x0: curX, x1: safeW });
  }

  const timeToX = (t: number): number => {
    if (t <= safeStart) return ((t - safeStart) / unfoldedTime) * usableW;
    if (t >= safeEnd) return safeW + ((t - safeEnd) / unfoldedTime) * usableW;
    for (const p of pieces) {
      if (t >= p.t0 && t <= p.t1) {
        const frac = (t - p.t0) / Math.max(1e-9, p.t1 - p.t0);
        return p.x0 + frac * (p.x1 - p.x0);
      }
    }
    return safeW;
  };

  const xToTime = (x: number): number => {
    const cx = Math.max(0, Math.min(safeW, x));
    for (const p of pieces) {
      if (cx >= p.x0 && cx <= p.x1) {
        const frac = (cx - p.x0) / Math.max(1e-9, p.x1 - p.x0);
        return p.t0 + frac * (p.t1 - p.t0);
      }
    }
    return safeEnd;
  };

  return { timeToX, xToTime, visibleFolds, effectiveSpan: unfoldedTime };
}

/**
 * Extracts active rising (`0→1`) or falling (`1→0`) clock edges from a signal row.
 */
export function extractClockEdges(
  row: SignalTraceRow | undefined | null,
  edge: "posedge" | "negedge" = "posedge",
): number[] {
  if (!row || row.segments.length === 0) return [];
  const edges: number[] = [];
  const target = edge === "negedge" ? "0" : "1";
  const prior = edge === "negedge" ? "1" : "0";
  const bitOf = (seg: SignalTraceRow["segments"][number]): string => {
    if (seg.bit4) return seg.bit4;
    const b = seg.bin?.trim() ?? "";
    return b.length > 0 ? b[b.length - 1] : seg.value.endsWith("1") ? "1" : seg.value.endsWith("0") ? "0" : "X";
  };

  for (let i = 1; i < row.segments.length; ++i) {
    const prev = bitOf(row.segments[i - 1]);
    const cur = bitOf(row.segments[i]);
    if (prev === prior && cur === target) {
      edges.push(row.segments[i].t_start);
    }
  }
  return edges;
}

/**
 * Computes signed cycle count between `tFrom` and `tTo` relative to extracted clock edges.
 */
export function countClockCyclesBetween(
  tFrom: number,
  tTo: number,
  clockEdges: readonly number[],
): number | null {
  if (clockEdges.length < 2) return null;
  const lo = Math.min(tFrom, tTo);
  const hi = Math.max(tFrom, tTo);
  if (hi === lo) return 0;
  let count = 0;
  for (const e of clockEdges) {
    if (e > lo && e <= hi) count += 1;
  }
  if (count === 0) {
    // Estimate fractional period from median edge spacing
    const period = clockEdges[1] - clockEdges[0];
    if (period > 0) {
      const approx = Math.round(((hi - lo) / period) * 10) / 10;
      return approx;
    }
  }
  return count;
}

/**
 * Automatically derives causal arrows from `sv++` evidence packets
 * (Driver Cone / X-Origin) and Active Downstream Loads (`trace_active_loads`).
 */
export function deriveCausalRelations(
  evidence: EvidencePacket | null | undefined,
  activeLoads: ActiveLoadsPayload | null | undefined,
  visibleSignals: ReadonlySet<string>,
): WaveRelation[] {
  const out: WaveRelation[] = [];
  const seen = new Set<string>();

  const ev = evidence as unknown as {
    cone?: Array<{
      signal?: string;
      path?: string;
      depth: number;
      time?: number;
      last_change_time?: number;
      value?: string;
      source_loc?: string | null;
      loc?: string | null;
    }>;
    payload?: {
      cone?: Array<{
        signal?: string;
        path?: string;
        depth: number;
        time?: number;
        last_change_time?: number;
        value?: string;
        source_loc?: string | null;
        loc?: string | null;
      }>;
      chain?: Array<{
        signal?: string;
        path?: string;
        depth: number;
        time?: number;
        last_change_time?: number;
        value?: string;
        source_loc?: string | null;
        loc?: string | null;
      }>;
    };
  } | null;

  const rawNodes = ev?.cone ?? ev?.payload?.cone ?? ev?.payload?.chain ?? [];
  const cone = Array.isArray(rawNodes)
    ? rawNodes
        .map((n) => ({
          signal: n.signal ?? n.path ?? "",
          depth: n.depth ?? 0,
          time: n.time ?? n.last_change_time ?? 0,
          value: n.value ?? "",
          loc: n.source_loc ?? n.loc ?? null,
        }))
        .filter((n) => n.signal.length > 0)
    : [];

  if (cone.length >= 2) {
    // Cone/chain nodes are ordered target -> upstream drivers (increasing depth).
    // Connect each deeper upstream driver (cause) -> shallower downstream node (effect).
    for (let i = 0; i < cone.length; ++i) {
      const dst = cone[i];
      if (!visibleSignals.has(dst.signal)) continue;
      // Pick closest immediate upstream driver with depth === dst.depth + 1 (or next node).
      const upstream = cone.filter(
        (n, j) => j > i && (n.depth === dst.depth + 1 || (dst.depth === 0 && n.depth === 1)),
      );
      const sources = upstream.length > 0 ? upstream : i + 1 < cone.length ? [cone[i + 1]] : [];
      for (const src of sources) {
        if (!visibleSignals.has(src.signal) || src.signal === dst.signal) continue;
        const srcTime = src.time;
        const dstTime = dst.time;
        const key = `cone:${src.signal}@${srcTime}->${dst.signal}@${dstTime}`;
        if (seen.has(key)) continue;
        seen.add(key);
        const isX = src.value.toLowerCase().includes("x") || dst.value.toLowerCase().includes("x");
        const locShort = dst.loc ? dst.loc.split("/").pop() : "";
        out.push({
          id: `causal-${out.length + 1}`,
          fromSignal: src.signal,
          fromTime: srcTime,
          toSignal: dst.signal,
          toTime: dstTime,
          style: "spline",
          label: isX
            ? locShort
              ? `X → ${locShort}`
              : "X-prop"
            : locShort || "drives",
          color: isX ? "rose" : "indigo",
          source: "causal",
        });
        if (out.length >= 16) break;
      }
      if (out.length >= 16) break;
    }
  }

  if (activeLoads && activeLoads.loads.length > 0 && visibleSignals.has(activeLoads.signal)) {
    const qTime = activeLoads.query_time ?? 0;
    for (const ld of activeLoads.loads.slice(0, 8)) {
      if (!visibleSignals.has(ld.signal) || ld.signal === activeLoads.signal) continue;
      const key = `load:${activeLoads.signal}@${qTime}->${ld.signal}@${qTime}`;
      if (seen.has(key)) continue;
      seen.add(key);
      out.push({
        id: `causal-load-${out.length + 1}`,
        fromSignal: activeLoads.signal,
        fromTime: qTime,
        toSignal: ld.signal,
        toTime: qTime,
        style: "ortho",
        label: ld.process_kind || "load",
        color: "cyan",
        source: "causal",
      });
    }
  }

  return out;
}

/**
 * Paints rising/falling edge arrowheads (`▲` / `▼`) directly on the reference clock lane,
 * plus the Tock cycle-index labels (`#0, #1, #2...`) inside the ruler band.
 */
export function paintRefClockOverlay(params: {
  ctx: CanvasRenderingContext2D;
  refClock: RefClockConfig;
  clockRow: SignalTraceRow | undefined;
  clockDisplayRow: Extract<DisplayRow, { kind: "signal" }> | undefined;
  clockEdges: readonly number[];
  tStart: number;
  tEnd: number;
  rulerH: number;
  safeW: number;
  safeH?: number;
  scrollY?: number;
  timeToX: (t: number) => number;
  pal: WaveformPalette;
}): void {
  const {
    ctx,
    refClock,
    clockDisplayRow,
    clockEdges,
    tStart,
    tEnd,
    rulerH,
    safeW,
    safeH = 1e9,
    scrollY = 0,
    timeToX,
    pal,
  } = params;
  if (clockEdges.length === 0) return;
  const edgeDir = refClock.edge ?? "posedge";
  const showArrows = refClock.showEdgeArrows !== false;
  const showCycleRuler = refClock.showCycleRuler !== false;

  ctx.save();

  // 1. Cycle-index labels centered inside each clock period in the ruler
  if (showCycleRuler) {
    ctx.font = '600 9.5px "IBM Plex Mono", ui-monospace, monospace';
    ctx.textAlign = "center";
    ctx.textBaseline = "bottom";
    let lastLabelX = -100;
    for (let i = 0; i < clockEdges.length; ++i) {
      const e0 = clockEdges[i];
      const e1 = i + 1 < clockEdges.length ? clockEdges[i + 1] : e0 + (i > 0 ? e0 - clockEdges[i - 1] : 10);
      if (e1 < tStart || e0 > tEnd) continue;
      const x0 = timeToX(e0);
      const x1 = timeToX(e1);
      const midX = (x0 + x1) / 2;
      if (midX < 10 || midX > safeW - 10) continue;
      if (midX - lastLabelX < 28) continue;
      lastLabelX = midX;

      ctx.fillStyle = pal.c2;
      ctx.fillText(`#${i}`, midX, rulerH - 1.5);
    }
  }

  // 2. Rising/falling edge arrowheads (▲ / ▼) on the reference clock lane
  if (showArrows && clockDisplayRow) {
    const laneY = clockDisplayRow.y - scrollY;
    if (laneY + clockDisplayRow.height > rulerH && laneY < safeH) {
      const padY = clockDisplayRow.height <= 22 ? 3 : 4;
      const top = laneY + padY;
      const bot = laneY + clockDisplayRow.height - padY;
      const midY = (top + bot) / 2;
      const arrowH = 4.5;
      const arrowW = 3.6;

      if (typeof ctx.clip === "function") {
        ctx.beginPath();
        ctx.rect(0, rulerH, safeW, Math.max(0, safeH - rulerH));
        ctx.clip();
      }
      ctx.fillStyle = pal.one;
      for (const t of clockEdges) {
        if (t < tStart || t > tEnd) continue;
        const x = timeToX(t);
        if (x < 2 || x > safeW - 2) continue;
        ctx.beginPath();
        if (edgeDir === "posedge") {
          ctx.moveTo(x, midY - arrowH);
          ctx.lineTo(x - arrowW, midY + arrowH * 0.7);
          ctx.lineTo(x + arrowW, midY + arrowH * 0.7);
        } else {
          ctx.moveTo(x, midY + arrowH);
          ctx.lineTo(x - arrowW, midY - arrowH * 0.7);
          ctx.lineTo(x + arrowW, midY - arrowH * 0.7);
        }
        ctx.closePath();
        ctx.fill();
      }
    }
  }

  ctx.restore();
}

/**
 * Paints vertical wavy break slashes (`≈`) for every visible folded dead-zone.
 */
export function paintTimeFoldsOverlay(params: {
  ctx: CanvasRenderingContext2D;
  visibleFolds: readonly VisibleTimeFold[];
  rulerH: number;
  safeH: number;
  timescale: TimescaleMeta;
  pal: WaveformPalette;
}): void {
  const { ctx, visibleFolds, rulerH, safeH, timescale, pal } = params;
  if (visibleFolds.length === 0) return;

  ctx.save();
  for (const vf of visibleFolds) {
    const w = Math.max(8, vf.x1 - vf.x0);
    const cx = (vf.x0 + vf.x1) / 2;

    // Mask out waveform region with subtle surface fill
    ctx.fillStyle = pal.rulerBg;
    ctx.fillRect(vf.x0, rulerH, w, safeH - rulerH);

    // Draw double wavy break lines (`≈` break glyph)
    const drawWaveLine = (offsetX: number) => {
      ctx.beginPath();
      const amp = 2.6;
      const stepY = 14;
      for (let y = rulerH; y <= safeH; y += stepY) {
        const yMid = y + stepY / 2;
        const yNext = Math.min(safeH, y + stepY);
        if (y === rulerH) {
          ctx.moveTo(cx + offsetX, y);
        }
        if (typeof ctx.quadraticCurveTo === "function") {
          ctx.quadraticCurveTo(cx + offsetX + amp, y + stepY * 0.25, cx + offsetX, yMid);
          ctx.quadraticCurveTo(cx + offsetX - amp, y + stepY * 0.75, cx + offsetX, yNext);
        } else {
          ctx.lineTo(cx + offsetX + amp, yMid);
          ctx.lineTo(cx + offsetX, yNext);
        }
      }
      ctx.stroke();
    };

    ctx.strokeStyle = pal.muted;
    ctx.lineWidth = 1.25;
    drawWaveLine(-3);
    drawWaveLine(3);

    // Compact fold pill in the ruler band showing skipped duration
    const dtTxt = formatDeltaAndFreq(vf.dt, timescale).deltaText;
    const tag = vf.fold.label ? `≈ ${vf.fold.label}` : `≈ +${dtTxt}`;
    ctx.font = '600 9px "IBM Plex Mono", ui-monospace, monospace';
    const tw =
      (typeof ctx.measureText === "function" ? ctx.measureText(tag).width : tag.length * 5.5) + 8;
    const pillX = Math.max(2, cx - tw / 2);
    ctx.fillStyle = pal.c2;
    ctx.fillRect(pillX, 3, tw, rulerH - 6);
    ctx.fillStyle = "#ffffff";
    ctx.textAlign = "center";
    ctx.textBaseline = "middle";
    ctx.fillText(tag, pillX + tw / 2, rulerH / 2);
  }
  ctx.restore();
}

function drawArrowhead(
  ctx: CanvasRenderingContext2D,
  tipX: number,
  tipY: number,
  angleRad: number,
  color: string,
): void {
  const len = 7.5;
  const spread = 0.42;
  ctx.save();
  ctx.fillStyle = color;
  ctx.beginPath();
  ctx.moveTo(tipX, tipY);
  ctx.lineTo(tipX - len * Math.cos(angleRad - spread), tipY - len * Math.sin(angleRad - spread));
  ctx.lineTo(tipX - len * Math.cos(angleRad + spread), tipY - len * Math.sin(angleRad + spread));
  ctx.closePath();
  ctx.fill();
  ctx.restore();
}

function formatRelationLabel(
  rel: WaveRelation,
  timescale: TimescaleMeta,
  clockEdges: readonly number[],
): string {
  const dt = Math.abs(rel.toTime - rel.fromTime);
  const dtText = formatDeltaAndFreq(dt, timescale).deltaText;
  const cyc = countClockCyclesBetween(rel.fromTime, rel.toTime, clockEdges);
  const cycSuffix = cyc !== null && dt > 0 ? ` (${cyc}c)` : "";

  if (rel.label && rel.label.trim().length > 0) {
    return rel.label
      .replace(/\{dt\}/g, dtText)
      .replace(/\{cyc\}/g, cyc !== null ? `${cyc}c` : dtText);
  }
  return dt > 0 ? `${dtText}${cycSuffix}` : "Δ0";
}

/**
 * Renders all signal-to-signal timing relations (auto-causal + manual/MCP)
 * as curved splines (`~>`), orthogonal elbows (`-|>`), straight vectors (`->`), or
 * double-ended latency spans (`<->`) with surface-backed pill labels.
 */
export function paintWaveRelationsOverlay(params: {
  ctx: CanvasRenderingContext2D;
  relations: readonly WaveRelation[];
  displayRows: readonly DisplayRow[];
  tStart: number;
  tEnd: number;
  safeW: number;
  safeH?: number;
  rulerH?: number;
  scrollY?: number;
  timeToX: (t: number) => number;
  timescale: TimescaleMeta;
  clockEdges: readonly number[];
  pal: WaveformPalette;
  pendingAnchor?: { signal: string; time: number } | null;
}): void {
  const {
    ctx,
    relations,
    displayRows,
    tStart,
    tEnd,
    safeW,
    safeH = 1e9,
    rulerH = 26,
    scrollY = 0,
    timeToX,
    timescale,
    clockEdges,
    pal,
    pendingAnchor,
  } = params;

  const rowCenterY = new Map<string, number>();
  for (const drow of displayRows) {
    if (drow.kind === "signal") {
      rowCenterY.set(drow.row.path, drow.y + drow.height / 2 - scrollY);
    }
  }

  ctx.save();
  if (typeof ctx.clip === "function" && Number.isFinite(safeH) && safeH < 1e8) {
    ctx.beginPath();
    ctx.rect(0, rulerH, safeW, Math.max(0, safeH - rulerH));
    ctx.clip();
  }

  const drawDot = (x: number, y: number, r: number, fill: string, strokeCol?: string) => {
    ctx.fillStyle = fill;
    if (typeof ctx.arc === "function") {
      ctx.beginPath();
      ctx.arc(x, y, r, 0, Math.PI * 2);
      ctx.fill();
      if (strokeCol) {
        ctx.strokeStyle = strokeCol;
        ctx.lineWidth = 1.5;
        ctx.stroke();
      }
    } else {
      ctx.fillRect(x - r, y - r, r * 2, r * 2);
    }
  };

  // Pending interactive arrow-mode source anchor indicator
  if (pendingAnchor) {
    const py = rowCenterY.get(pendingAnchor.signal);
    if (py !== undefined && pendingAnchor.time >= tStart && pendingAnchor.time <= tEnd) {
      drawDot(timeToX(pendingAnchor.time), py, 5.5, pal.c2, "#ffffff");
    }
  }

  for (const rel of relations) {
    const y1 = rowCenterY.get(rel.fromSignal);
    const y2 = rowCenterY.get(rel.toSignal);
    if (y1 === undefined || y2 === undefined) continue;
    // Skip only if BOTH endpoints lie completely outside the visible viewport on the same side
    if (
      (rel.fromTime < tStart && rel.toTime < tStart) ||
      (rel.fromTime > tEnd && rel.toTime > tEnd)
    ) {
      continue;
    }

    const x1 = Math.max(-20, Math.min(safeW + 20, timeToX(rel.fromTime)));
    const x2 = Math.max(-20, Math.min(safeW + 20, timeToX(rel.toTime)));
    const style: WaveRelationStyle = rel.style ?? "spline";
    const stroke = colorHexForPreset(rel.color) ?? (rel.source === "causal" ? pal.c2 : "#4f46e5");

    ctx.save();
    ctx.strokeStyle = stroke;
    ctx.fillStyle = stroke;
    ctx.lineWidth = rel.source === "causal" ? 1.5 : 1.75;
    if (rel.source === "causal" && typeof ctx.setLineDash === "function") {
      ctx.setLineDash([4, 2.5]);
    }

    // Origin anchor dot
    drawDot(x1, y1, 3.2, stroke);

    let labelX = (x1 + x2) / 2;
    let labelY = (y1 + y2) / 2;

    if (style === "spline") {
      const dx = x2 - x1;
      const dy = y2 - y1;
      const bow = Math.max(24, Math.min(84, Math.abs(dx) * 0.42 + (Math.abs(dx) < 12 ? 32 : 0)));
      const cp1x = x1 + (dx >= 0 ? bow : -bow);
      const cp1y = y1 + dy * 0.12;
      const cp2x = x2 - (dx >= 0 ? bow : -bow);
      const cp2y = y2 - dy * 0.12;

      ctx.beginPath();
      ctx.moveTo(x1, y1);
      if (typeof ctx.bezierCurveTo === "function") {
        ctx.bezierCurveTo(cp1x, cp1y, cp2x, cp2y, x2, y2);
      } else {
        ctx.lineTo(x2, y2);
      }
      ctx.stroke();

      // Evaluate cubic Bezier midpoint (t=0.5) & end tangent
      labelX = 0.125 * x1 + 0.375 * cp1x + 0.375 * cp2x + 0.125 * x2;
      labelY = 0.125 * y1 + 0.375 * cp1y + 0.375 * cp2y + 0.125 * y2;
      const endAngle = Math.atan2(y2 - cp2y, x2 - cp2x);
      if (typeof ctx.setLineDash === "function") ctx.setLineDash([]);
      drawArrowhead(ctx, x2, y2, endAngle, stroke);
    } else if (style === "ortho") {
      const midX = Math.abs(x2 - x1) < 12 ? x1 + 18 : x1 + (x2 - x1) * 0.5;
      ctx.beginPath();
      ctx.moveTo(x1, y1);
      ctx.lineTo(midX, y1);
      ctx.lineTo(midX, y2);
      ctx.lineTo(x2, y2);
      ctx.stroke();
      labelX = midX;
      labelY = (y1 + y2) / 2;
      const endAngle = x2 >= midX ? 0 : Math.PI;
      if (typeof ctx.setLineDash === "function") ctx.setLineDash([]);
      drawArrowhead(ctx, x2, y2, endAngle, stroke);
    } else if (style === "span") {
      // Double-ended timing/latency span (<->) with vertical witness lines
      const spanY = Math.min(y1, y2) === y1 && y1 === y2 ? y1 - 8 : (y1 + y2) / 2;
      ctx.beginPath();
      ctx.moveTo(x1, y1);
      ctx.lineTo(x1, spanY);
      ctx.moveTo(x2, y2);
      ctx.lineTo(x2, spanY);
      ctx.moveTo(x1, spanY);
      ctx.lineTo(x2, spanY);
      ctx.stroke();
      labelX = (x1 + x2) / 2;
      labelY = spanY;
      if (typeof ctx.setLineDash === "function") ctx.setLineDash([]);
      drawArrowhead(ctx, x2, spanY, x2 >= x1 ? 0 : Math.PI, stroke);
      drawArrowhead(ctx, x1, spanY, x1 <= x2 ? Math.PI : 0, stroke);
    } else {
      // Straight vector (->)
      ctx.beginPath();
      ctx.moveTo(x1, y1);
      ctx.lineTo(x2, y2);
      ctx.stroke();
      const angle = Math.atan2(y2 - y1, x2 - x1);
      if (typeof ctx.setLineDash === "function") ctx.setLineDash([]);
      drawArrowhead(ctx, x2, y2, angle, stroke);
    }

    // Centered pill label with surface backdrop (never collides with wave lines)
    const text = formatRelationLabel(rel, timescale, clockEdges);
    if (text) {
      ctx.font = '600 9.5px "IBM Plex Mono", ui-monospace, monospace';
      const tw =
        (typeof ctx.measureText === "function" ? ctx.measureText(text).width : text.length * 6) +
        10;
      const th = 15;
      const px = Math.max(4, Math.min(safeW - tw - 4, labelX - tw / 2));
      const py = labelY - th / 2;
      ctx.fillStyle = pal.bg;
      ctx.strokeStyle = stroke;
      ctx.lineWidth = 1;
      if (typeof ctx.roundRect === "function") {
        ctx.beginPath();
        ctx.roundRect(px, py, tw, th, 4);
        ctx.fill();
        ctx.stroke();
      } else {
        ctx.fillRect(px, py, tw, th);
        if (typeof ctx.strokeRect === "function") {
          ctx.strokeRect(px, py, tw, th);
        }
      }

      ctx.fillStyle = stroke;
      ctx.textAlign = "center";
      ctx.textBaseline = "middle";
      ctx.fillText(text, px + tw / 2, py + th / 2 + 0.5);
    }

    ctx.restore();
  }

  ctx.restore();
}
