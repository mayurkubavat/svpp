// Always-visible EDA Vertical & Horizontal Scrollbars for `svWave`.

import type { MouseEvent, RefObject } from "react";
import { formatTimeWithUnit, type TimescaleMeta } from "./timescale";

/** Props for {@link WaveVerticalScrollbar}. */
export interface WaveVerticalScrollbarProps {
  trackRef: RefObject<HTMLDivElement>;
  canScrollY: boolean;
  effectiveScrollTop: number;
  maxScrollY: number;
  effectiveCanvasH: number;
  totalH: number;
  rowCount: number;
  thumbTopPct: number;
  thumbHeightPct: number;
  onScrollTo: (nextTop: number) => void;
  onTrackMouseDown: (e: MouseEvent<HTMLDivElement>) => void;
  onThumbMouseDown: (e: MouseEvent<HTMLDivElement>) => void;
}

/** Always-visible vertical scrollbar with step buttons for scrolling `svWave` rows. */
export function WaveVerticalScrollbar({
  trackRef,
  canScrollY,
  effectiveScrollTop,
  maxScrollY,
  effectiveCanvasH,
  totalH,
  rowCount,
  thumbTopPct,
  thumbHeightPct,
  onScrollTo,
  onTrackMouseDown,
  onThumbMouseDown,
}: WaveVerticalScrollbarProps) {
  return (
    <div
      className={`wave-vscroll-col ${canScrollY ? "scrollable" : "full"}`}
      data-testid="wave-vscroll"
      aria-label="Waveform vertical scrollbar"
    >
      <button
        type="button"
        className="wave-vscroll-btn"
        data-testid="wave-vscroll-up"
        aria-label="Scroll signals up"
        disabled={!canScrollY || effectiveScrollTop <= 0}
        onClick={() => onScrollTo(effectiveScrollTop - Math.max(60, effectiveCanvasH * 0.4))}
        title="Scroll signals up"
      >
        ▲
      </button>
      <div
        ref={trackRef}
        className={`wave-vscroll-track ${canScrollY ? "scrollable" : "full"}`}
        data-testid="wave-vscroll-track"
        role="scrollbar"
        aria-orientation="vertical"
        aria-valuemin={0}
        aria-valuemax={maxScrollY}
        aria-valuenow={effectiveScrollTop}
        onMouseDown={onTrackMouseDown}
      >
        <div
          className="wave-vscroll-thumb"
          data-testid="wave-vscroll-thumb"
          style={{
            top: `${thumbTopPct}%`,
            height: `${thumbHeightPct}%`,
          }}
          onMouseDown={onThumbMouseDown}
          title={
            canScrollY
              ? `Showing ${effectiveCanvasH}px of ${totalH}px (${rowCount} rows)`
              : `All ${rowCount} rows visible`
          }
        />
      </div>
      <button
        type="button"
        className="wave-vscroll-btn"
        data-testid="wave-vscroll-down"
        aria-label="Scroll signals down"
        disabled={!canScrollY || effectiveScrollTop >= maxScrollY}
        onClick={() => onScrollTo(effectiveScrollTop + Math.max(60, effectiveCanvasH * 0.4))}
        title="Scroll signals down"
      >
        ▼
      </button>
    </div>
  );
}

/** Props for {@link WaveHorizontalScrollbar}. */
export interface WaveHorizontalScrollbarProps {
  trackRef: RefObject<HTMLDivElement>;
  isZoomedIn: boolean;
  tStart: number;
  tEnd: number;
  endMax: number;
  visibleSpan: number;
  step: number;
  thumbLeftPct: number;
  thumbWidthPct: number;
  timescale: TimescaleMeta;
  onPanDelta: (delta: number) => void;
  onTrackMouseDown: (e: MouseEvent<HTMLDivElement>) => void;
  onThumbMouseDown: (e: MouseEvent<HTMLDivElement>) => void;
}

/** Always-visible horizontal scrollbar for panning zoomed `svWave` time windows. */
export function WaveHorizontalScrollbar({
  trackRef,
  isZoomedIn,
  tStart,
  tEnd,
  endMax,
  visibleSpan,
  step,
  thumbLeftPct,
  thumbWidthPct,
  timescale,
  onPanDelta,
  onTrackMouseDown,
  onThumbMouseDown,
}: WaveHorizontalScrollbarProps) {
  return (
    <div className="wave-hscroll-row" data-testid="wave-hscroll" aria-label="Waveform horizontal scrollbar">
      <div className="wave-hscroll-spacer small muted mono">
        {isZoomedIn ? `${(endMax / Math.max(1, visibleSpan)).toFixed(1)}×` : "100%"}
      </div>
      <div className="wave-hscroll-controls">
        <button
          type="button"
          className="wave-hscroll-btn"
          data-testid="wave-hscroll-left"
          aria-label="Pan waveform left"
          disabled={!isZoomedIn || tStart <= 0}
          onClick={() => onPanDelta(-Math.max(step, visibleSpan * 0.25))}
          title="Scroll timeline left"
        >
          ◀
        </button>
        <div
          ref={trackRef}
          className={`wave-hscroll-track ${isZoomedIn ? "zoomed" : "full"}`}
          data-testid="wave-hscroll-track"
          role="scrollbar"
          aria-orientation="horizontal"
          aria-valuemin={0}
          aria-valuemax={endMax}
          aria-valuenow={tStart}
          onMouseDown={onTrackMouseDown}
        >
          <div
            className="wave-hscroll-thumb"
            data-testid="wave-hscroll-thumb"
            style={{
              left: `${thumbLeftPct}%`,
              width: `${thumbWidthPct}%`,
            }}
            onMouseDown={onThumbMouseDown}
            title={`Viewport [${formatTimeWithUnit(tStart, timescale)} .. ${formatTimeWithUnit(tEnd, timescale)}] of ${formatTimeWithUnit(endMax, timescale)}`}
          />
        </div>
        <button
          type="button"
          className="wave-hscroll-btn"
          data-testid="wave-hscroll-right"
          aria-label="Pan waveform right"
          disabled={!isZoomedIn || tEnd >= endMax}
          onClick={() => onPanDelta(Math.max(step, visibleSpan * 0.25))}
          title="Scroll timeline right"
        >
          ▶
        </button>
      </div>
    </div>
  );
}
