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

export interface CanvasNanViolation {
  method: string;
  args: unknown[];
}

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

export function getGlobalCanvasAudit(): CanvasAuditStats {
  return {
    ...gAuditStats,
    nanViolations: [...gAuditStats.nanViolations],
  };
}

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
