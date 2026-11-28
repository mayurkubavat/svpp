// High-DPI Interactive 4-State Waveform Viewer (`<canvas>` + signal gutter):
// - 1-bit scalars: `0` cyan/teal bottom rail, `1` emerald top rail, `X` red hatched box, `Z` amber mid-line
// - Multi-bit buses: hexagonal envelopes with radix formatting (`hex` | `bin` | `dec` | `signed`)
// - Mouse-wheel zoom anchored at pointer, click-drag pan, click C1 / Shift+click C2 with Δt
// - Causal-cone row tint, clickable `UiAnnotation` timeline flags, and signal reorder/remove

import { useCallback, useEffect, useRef, useState } from "react";
import type {
  Radix,
  SignalTraceRow,
  UiAnnotation,
  WaveSegment,
  WaveformWindowPayload,
} from "../types";

const RULER_H = 26;
const ROW_H = 30;
const HEX_BEVEL = 5;

function formatSegValue(seg: WaveSegment, width: number, radix: Radix): string {
  if (width <= 1) return seg.bit4 ?? seg.value;
  if (seg.has_x && seg.hex.toLowerCase().replace(/x/g, "") === "") return `${width}'hx`;
  if (seg.has_z && seg.hex.toLowerCase().replace(/z/g, "") === "") return `${width}'bz`;
  switch (radix) {
    case "bin":
      return `0b${seg.bin}`;
    case "dec":
      return seg.dec ?? seg.value;
    case "signed":
      return seg.signed_dec ?? seg.value;
    case "hex":
    default:
      return `0x${seg.hex}`;
  }
}

function formatC1Value(row: SignalTraceRow, radix: Radix): string {
  if (row.width <= 1) return row.value_at_c1;
  switch (radix) {
    case "bin":
      return `${row.width}'b${row.bin_at_c1}`;
    case "dec":
      return row.dec_at_c1 ?? row.value_at_c1;
    case "signed":
      return row.signed_dec_at_c1 ?? row.value_at_c1;
    case "hex":
    default:
      return `${row.width}'h${row.hex_at_c1}`;
  }
}

function niceTickStep(span: number, widthPx: number): number {
  const approxCount = Math.max(3, Math.floor(widthPx / 95));
  const raw = span / approxCount;
  const pow = Math.pow(10, Math.floor(Math.log10(Math.max(1, raw))));
  const frac = raw / pow;
  const mult = frac <= 1 ? 1 : frac <= 2 ? 2 : frac <= 5 ? 5 : 10;
  return Math.max(1, Math.round(mult * pow));
}

export function TraceView({
  waveform,
  annotations,
  radix,
  dark,
  selectedSignal,
  onSelectSignal,
  onFocusTime,
  onZoomBy,
  onReorderSignal,
  onRemoveSignal,
  onRunCone,
  onRunXOrigin,
}: {
  waveform: WaveformWindowPayload | null;
  annotations: UiAnnotation[];
  radix: Radix;
  dark: boolean;
  selectedSignal: string | null;
  onSelectSignal: (path: string) => void;
  onFocusTime: (tStart: number, tEnd: number, c1: number | null, c2: number | null) => void;
  onZoomBy: (factor: number, anchorTime?: number) => void;
  onReorderSignal: (path: string, delta: -1 | 1) => void;
  onRemoveSignal: (path: string) => void;
  onRunCone: (path: string) => void;
  onRunXOrigin: (path: string) => void;
}) {
  const canvasHostRef = useRef<HTMLDivElement>(null);
  const canvasRef = useRef<HTMLCanvasElement>(null);
  const [canvasW, setCanvasW] = useState(640);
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
  const totalH = RULER_H + Math.max(1, rows.length) * ROW_H + 8;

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

  // Paint crisp HiDPI 4-state waveforms.
  useEffect(() => {
    const canvas = canvasRef.current;
    if (!canvas) return;
    const ctx = canvas.getContext("2d");
    if (!ctx) return;

    const dpr = Math.max(1, Math.min(3, window.devicePixelRatio || 1));
    canvas.width = Math.round(canvasW * dpr);
    canvas.height = Math.round(totalH * dpr);
    ctx.setTransform(dpr, 0, 0, dpr, 0, 0);

    const pal = dark
      ? {
          bg: "#171715",
          rowAlt: "#1c1c1a",
          rowCone: "rgba(95, 179, 171, 0.13)",
          rulerBg: "#232321",
          grid: "#2c2b28",
          border: "#353430",
          text: "#e6e3dc",
          muted: "#9c988d",
          one: "#5dbb82",
          zero: "#56b2f0",
          x: "#f2766b",
          xFill: "rgba(242, 118, 107, 0.22)",
          z: "#e0ae4a",
          zFill: "rgba(224, 174, 74, 0.16)",
          busFill: "rgba(95, 179, 171, 0.14)",
          busStroke: "#5fb3ab",
          c1: "#f5c542",
          c2: "#56b2f0",
          annErr: "#f2766b",
          annWarn: "#e0ae4a",
          annInfo: "#5fb3ab",
        }
      : {
          bg: "#fdfcfa",
          rowAlt: "#f6f5f1",
          rowCone: "rgba(29, 95, 91, 0.09)",
          rulerBg: "#eeece5",
          grid: "#e3e0d7",
          border: "#d9d5ca",
          text: "#22211e",
          muted: "#6a665d",
          one: "#2f7a4c",
          zero: "#1d6fa5",
          x: "#b42318",
          xFill: "rgba(180, 35, 24, 0.14)",
          z: "#a16207",
          zFill: "rgba(161, 98, 7, 0.12)",
          busFill: "rgba(29, 95, 91, 0.09)",
          busStroke: "#1d5f5b",
          c1: "#c27803",
          c2: "#1d6fa5",
          annErr: "#b42318",
          annWarn: "#a16207",
          annInfo: "#1d5f5b",
        };

    // Background & Ruler
    ctx.fillStyle = pal.bg;
    ctx.fillRect(0, 0, canvasW, totalH);
    ctx.fillStyle = pal.rulerBg;
    ctx.fillRect(0, 0, canvasW, RULER_H);
    ctx.strokeStyle = pal.border;
    ctx.beginPath();
    ctx.moveTo(0, RULER_H + 0.5);
    ctx.lineTo(canvasW, RULER_H + 0.5);
    ctx.stroke();

    // Vertical grid & ruler ticks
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

    // Signal rows
    rows.forEach((row, idx) => {
      const y0 = RULER_H + idx * ROW_H;
      const top = y0 + 5;
      const bot = y0 + ROW_H - 5;
      const mid = (top + bot) / 2;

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

      let prevY: number | null = null;
      for (const seg of row.segments) {
        const x1 = Math.max(0, timeToX(seg.t_start));
        const x2 = Math.min(canvasW, timeToX(seg.t_end));
        if (x2 <= x1 + 0.25) continue;

        if (row.width <= 1) {
          // 1-bit scalar rendering
          if (seg.has_x || seg.bit4 === "X") {
            ctx.fillStyle = pal.xFill;
            ctx.fillRect(x1, top, x2 - x1, bot - top);
            // Red diagonal hatch for X state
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
            ctx.strokeStyle = isOne ? pal.one : pal.zero;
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
          // Multi-bit hexagonal bus envelope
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
            ctx.strokeStyle = pal.busStroke;
          }
          ctx.lineWidth = 1.3;
          ctx.stroke();

          if (w > 26) {
            const label = formatSegValue(seg, row.width, radix);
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

    // Annotations vertical markers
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

    // Cursor C2 (secondary)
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

    // Cursor C1 (primary)
    if (c1 !== null && c1 >= tStart && c1 <= tEnd) {
      const x = Math.round(timeToX(c1)) + 0.5;
      ctx.strokeStyle = pal.c1;
      ctx.lineWidth = 1.75;
      ctx.beginPath();
      ctx.moveTo(x, 0);
      ctx.lineTo(x, totalH);
      ctx.stroke();
    }
  }, [rows, annotations, canvasW, totalH, tStart, tEnd, c1, c2, radix, dark, timeToX]);

  const onWheel = (e: React.WheelEvent<HTMLCanvasElement>) => {
    e.preventDefault();
    const rect = e.currentTarget.getBoundingClientRect();
    const anchor = xToTime(e.clientX - rect.left);
    const factor = e.deltaY < 0 ? 0.78 : 1.28;
    onZoomBy(factor, anchor);
  };

  const onMouseDown = (e: React.MouseEvent<HTMLCanvasElement>) => {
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

  return (
    <div className="trace-wrap" data-testid="trace-view">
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
            <span>@ C1</span>
          </div>
          {rows.length === 0 ? (
            <p className="empty small">Pin signals from Design Tree.</p>
          ) : (
            rows.map((row, idx) => (
              <div
                key={row.path}
                className={`trace-label-row ${row.in_cone ? "causal-sig" : ""} ${selectedSignal === row.path ? "selected-sig" : ""}`}
                onClick={() => onSelectSignal(row.path)}
              >
                <span className="trace-sig-name mono ellipsis" title={row.path}>
                  {row.name}
                  {row.width > 1 && <span className="muted">[{row.width - 1}:0]</span>}
                </span>
                <span
                  className={`trace-sig-val mono ${row.has_x_at_c1 ? "val-x" : row.has_z_at_c1 ? "val-z" : ""}`}
                >
                  {formatC1Value(row, radix)}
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
                    disabled={idx === 0}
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
                    disabled={idx === rows.length - 1}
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
            ))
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
            onMouseLeave={() => {
              dragRef.current = null;
            }}
          />
        </div>
      </div>

      <div className="trace-footer small muted mono">
        <span>
          Window [{tStart}, {tEnd}] / {endMax} ticks
        </span>
        <span className="spacer" />
        <span>Scroll: zoom · Drag: pan · Click: C1 · Shift+Click: C2</span>
      </div>
    </div>
  );
}
