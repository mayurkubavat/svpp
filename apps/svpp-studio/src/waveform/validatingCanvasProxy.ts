// =============================================================================
// apps/svpp-studio/src/waveform/validatingCanvasProxy.ts
// W3C Canvas2D Silent NaN / Infinity Coordinate Trap & Draw Call Auditor
// =============================================================================
// Per the W3C HTML Canvas 2D Context specification, passing `NaN` or `Infinity`
// to drawing methods (moveTo, lineTo, fillRect, strokeRect, fillText, etc.) is
// silently ignored with zero JS exceptions. Wrapping the 2D context in this
// lightweight Proxy traps non-finite arguments immediately so extreme zooms,
// collapsed Dockview panes, or single-timestamp traces can never silently erase
// waveforms.

/** Record of a non-finite (`NaN`/`Infinity`) argument passed to a Canvas2D method. */
export interface CanvasNanViolation {
  method: string;
  args: unknown[];
}

/** Aggregated Canvas2D draw-call and coordinate integrity audit metrics. */
export interface CanvasAuditStats {
  renders: number;
  drawCalls: number;
  nanViolations: CanvasNanViolation[];
  lastWidth: number;
  lastHeight: number;
  lastRowCount: number;
  lastTStart: number;
  lastTEnd: number;
}

const gAuditStats: CanvasAuditStats = {
  renders: 0,
  drawCalls: 0,
  nanViolations: [],
  lastWidth: 0,
  lastHeight: 0,
  lastRowCount: 0,
  lastTStart: 0,
  lastTEnd: 0,
};

/** Returns a shallow snapshot of the global Canvas2D coordinate audit counters. */
export function getGlobalCanvasAudit(): CanvasAuditStats {
  return {
    ...gAuditStats,
    nanViolations: [...gAuditStats.nanViolations],
  };
}

/** Resets all global Canvas2D audit counters and recorded NaN violations. */
export function resetGlobalCanvasAudit(): void {
  gAuditStats.renders = 0;
  gAuditStats.drawCalls = 0;
  gAuditStats.nanViolations = [];
  gAuditStats.lastWidth = 0;
  gAuditStats.lastHeight = 0;
  gAuditStats.lastRowCount = 0;
  gAuditStats.lastTStart = 0;
  gAuditStats.lastTEnd = 0;
}

/** Records dimensions and viewport metadata for the latest `svWave` render pass. */
export function recordCanvasRenderMeta(meta: {
  width: number;
  height: number;
  rowCount: number;
  tStart: number;
  tEnd: number;
}): void {
  gAuditStats.renders += 1;
  gAuditStats.lastWidth = meta.width;
  gAuditStats.lastHeight = meta.height;
  gAuditStats.lastRowCount = meta.rowCount;
  gAuditStats.lastTStart = meta.tStart;
  gAuditStats.lastTEnd = meta.tEnd;
}

/** Wraps a `CanvasRenderingContext2D` in a Proxy that traps any non-finite numeric argument. */
export function createValidatingContext(
  realCtx: CanvasRenderingContext2D,
  stats: CanvasAuditStats = gAuditStats,
): CanvasRenderingContext2D {
  return new Proxy(realCtx, {
    get(target, prop) {
      const value = Reflect.get(target, prop, target);
      if (typeof value !== "function") {
        return value;
      }
      return (...args: unknown[]) => {
        stats.drawCalls += 1;
        for (const arg of args) {
          if (typeof arg === "number" && !Number.isFinite(arg)) {
            if (stats.nanViolations.length < 64) {
              stats.nanViolations.push({ method: String(prop), args: [...args] });
            }
            break;
          }
        }
        return (value as (...a: unknown[]) => unknown).apply(target, args);
      };
    },
    set(target, prop, value) {
      return Reflect.set(target, prop, value, target);
    },
  });
}
