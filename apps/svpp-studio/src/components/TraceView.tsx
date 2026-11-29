// VCS / Verdi-Grade Interactive 4-State + Analog Waveform Viewer (`TraceView`).
// Modularized under `src/waveform/`:
// - `timescale.ts`: SV timescale precision snapping, unit formatting & magnetic edge snap
// - `markers.ts` + `MarkerStrip.tsx`: named, color-coded markers + `.svppw` persistence
// - `waveSearch.ts`: forward/backward value, edge & X/Z search + Tab transition stepping
// - `formatters.ts`: Hex / Bin / Unsigned / Signed / Octal / ASCII + analog scaling
// - `canvasRenderer.ts`: HiDPI 2D canvas renderer (digital, analog step, analog linear, variable row heights)
// - `WaveformToolbar.tsx`: zoom history, snap-edge, markers, delta-cycle inspector, search bar
// - `TraceContextMenu.tsx`: Portal right-click menu (`z-index: 10000`, zero occlusion)

import { useCallback, useEffect, useMemo, useRef, useState } from "react";
import { backend } from "../backend";
import { useStudioStore } from "../store/studioStore";
import type { ThemeId } from "../themes";
import type {
  DeltaCycleEntry,
  Radix,
  SignalTraceRow,
  TraceGroup,
  TraceSignalConfig,
  UiAnnotation,
  WaveMarker,
  WaveRelationStyle,
  WaveformWindowPayload,
} from "../types";
import {
  findDisplayRowAtY,
  renderWaveformCanvas,
  rowHeightForDisplayKind,
  RULER_H,
  type DisplayRow,
  type HoverSnapIndicator,
} from "../waveform/canvasRenderer";
import {
  createTimelineProjection,
  deriveCausalRelations,
} from "../waveform/diagramOverlays";
import {
  colorHexForPreset,
  formatC1Value,
  formatSegValue,
  synthesizeBitRow,
  TRACE_COLOR_PRESETS,
} from "../waveform/formatters";
import { MarkerRulerFlags, MarkersPanel } from "../waveform/MarkerStrip";
import {
  findMagneticEdgeTime,
  formatDeltaAndFreq,
  formatTimeWithUnit,
  resolveTimescale,
  snapToTimescale,
} from "../waveform/timescale";
import { TraceContextMenu } from "../waveform/TraceContextMenu";
import { WaveformToolbar } from "../waveform/WaveformToolbar";
import {
  findAdjacentTransition,
  findNextWaveMatch,
  type WaveSearchMode,
} from "../waveform/waveSearch";
import "../waveform/waveform.css";

export { formatC1Value, formatSegValue, TRACE_COLOR_PRESETS };

export const DND_SIGNAL_MIME = "application/x-svpp-signal";
export const DND_SIGNALS_MIME = "application/x-svpp-signals";
export const DND_WAVE_TRACE_MIME = "application/x-svpp-wave-trace";
export const DND_REORDER_MIME = "application/x-svpp-reorder";

export const ALLOWED_WAVE_DND_MIMES = [
  DND_SIGNAL_MIME,
  DND_SIGNALS_MIME,
  DND_WAVE_TRACE_MIME,
  DND_REORDER_MIME,
] as const;

/**
 * Strict DnD MIME check: returns true ONLY for SV++ signal/trace drags.
 * Never returns true for Dockview panel/tab drags so pane rearrangement is never hijacked.
 */
export function hasAllowedWaveDndMime(dt: DataTransfer | null | undefined): boolean {
  if (!dt) return false;
  const types = Array.from(dt.types ?? []);
  if (types.some((t) => (ALLOWED_WAVE_DND_MIMES as readonly string[]).includes(t))) {
    return true;
  }
  // jsdom test fallback where mock DataTransfer.types is not updated by setData()
  for (const mime of ALLOWED_WAVE_DND_MIMES) {
    try {
      if (dt.getData(mime)) return true;
    } catch {
      // ignore restricted dragover read
    }
  }
  return false;
}

function extractDroppedSignals(dt: DataTransfer | null): string[] {
  if (!dt) return [];
  for (const mime of [DND_SIGNALS_MIME, DND_SIGNAL_MIME]) {
    const raw = dt.getData(mime);
    if (!raw) continue;
    try {
      const parsed = JSON.parse(raw);
      if (Array.isArray(parsed)) {
        const list = parsed.filter((s): s is string => typeof s === "string" && s.length > 0);
        if (list.length > 0) return list;
      } else if (typeof parsed === "string" && parsed.trim().length > 0) {
        return [parsed.trim()];
      }
    } catch {
      const lines = raw
        .split(/\r?\n/)
        .map((s) => s.trim())
        .filter(Boolean);
      if (lines.length > 0) return lines;
    }
  }
  return [];
}

function extractReorderPath(dt: DataTransfer | null): string {
  if (!dt) return "";
  return dt.getData(DND_WAVE_TRACE_MIME) || dt.getData(DND_REORDER_MIME) || "";
}

function isTypingElement(target: EventTarget | null): boolean {
  if (!(target instanceof HTMLElement)) return false;
  const tag = target.tagName;
  return tag === "INPUT" || tag === "TEXTAREA" || tag === "SELECT" || target.isContentEditable;
}

interface ContextMenuState {
  x: number;
  y: number;
  path: string;
}

interface RubberBandState {
  startX: number;
  curX: number;
  leftPx: number;
  widthPx: number;
  direction: "ltr" | "rtl";
  t0: number;
  t1: number;
}

type PointerGesture =
  | {
      mode: "zoom";
      startX: number;
      curX: number;
      startClientX: number;
      startRow: SignalTraceRow | null;
      moved: boolean;
    }
  | {
      mode: "pan";
      startClientX: number;
      origStart: number;
      origEnd: number;
      moved: boolean;
    };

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
  onReorderSignal?: (path: string, delta: -1 | 1) => void;
  onMoveSignalTo?: (fromPath: string, toPath: string) => void;
  onAddSignals?: (paths: string[]) => void;
  onRemoveSignal: (path: string) => void;
  onRunCone: (path: string) => void;
  onRunXOrigin: (path: string) => void;
  onOpenForce?: (path: string) => void;
  onSetSignalConfig?: (path: string, partial: Partial<TraceSignalConfig>) => void;
  onToggleExpandBus?: (path: string) => void;
  onCreateGroup?: (name: string, initialSignal?: string, parentId?: string | null) => string;
  onRenameGroup?: (groupId: string, name: string) => void;
  onToggleGroup?: (groupId: string) => void;
  onDeleteGroup?: (groupId: string) => void;
  onAssignSignalGroup?: (path: string, groupId: string | null) => void;
}) {
  // Additional Track 4 waveform state from central Zustand store (no App.tsx prop edits needed)
  const workspace = useStudioStore((s) => s.workspace);
  const lastActiveLoads = useStudioStore((s) => s.lastActiveLoads);
  const waveMarkers = useStudioStore((s) => s.waveMarkers);
  const waveRelations = useStudioStore((s) => s.waveRelations);
  const waveTimeFolds = useStudioStore((s) => s.waveTimeFolds);
  const refClock = useStudioStore((s) => s.refClock);
  const showCausalArrows = useStudioStore((s) => s.showCausalArrows);
  const addWaveRelation = useStudioStore((s) => s.addWaveRelation);
  const clearWaveRelations = useStudioStore((s) => s.clearWaveRelations);
  const addTimeFold = useStudioStore((s) => s.addTimeFold);
  const removeTimeFold = useStudioStore((s) => s.removeTimeFold);
  const clearTimeFolds = useStudioStore((s) => s.clearTimeFolds);
  const setRefClock = useStudioStore((s) => s.setRefClock);
  const setShowCausalArrows = useStudioStore((s) => s.setShowCausalArrows);
  const snapToEdge = useStudioStore((s) => s.snapToEdge);
  const zoomHistory = useStudioStore((s) => s.zoomHistory);
  const zoomHistoryIndex = useStudioStore((s) => s.zoomHistoryIndex);
  const addWaveMarker = useStudioStore((s) => s.addWaveMarker);
  const renameWaveMarker = useStudioStore((s) => s.renameWaveMarker);
  const recolorWaveMarker = useStudioStore((s) => s.recolorWaveMarker);
  const deleteWaveMarker = useStudioStore((s) => s.deleteWaveMarker);
  const setSnapToEdge = useStudioStore((s) => s.setSnapToEdge);
  const zoomToWindow = useStudioStore((s) => s.zoomToWindow);
  const zoomBack = useStudioStore((s) => s.zoomBack);
  const zoomForward = useStudioStore((s) => s.zoomForward);
  const fitAll = useStudioStore((s) => s.fitAll);
  const whySignalValue = useStudioStore((s) => s.whySignalValue);
  const goToSignalSource = useStudioStore((s) => s.goToSignalSource);
  const focusSource = useStudioStore((s) => s.focusSource);
  const storeRunCone = useStudioStore((s) => s.runCone);
  const runTraceLoads = useStudioStore((s) => s.runTraceLoads);
  const openDockPanel = useStudioStore((s) => s.openDockPanel);
  const assertionsReport = useStudioStore((s) => s.assertionsReport);
  const powerReport = useStudioStore((s) => s.powerReport);
  const diffOverlay = useStudioStore((s) => s.diffOverlay);
  const showSvaOverlay = useStudioStore((s) => s.showSvaOverlay);
  const showUpfOverlay = useStudioStore((s) => s.showUpfOverlay);
  const showDiffOverlay = useStudioStore((s) => s.showDiffOverlay);
  const marchingMode = useStudioStore((s) => s.marchingMode);
  const clearDiffOverlay = useStudioStore((s) => s.clearDiffOverlay);

  const rootRef = useRef<HTMLDivElement>(null);
  const traceGridRef = useRef<HTMLDivElement>(null);
  const canvasHostRef = useRef<HTMLDivElement>(null);
  const canvasRef = useRef<HTMLCanvasElement>(null);
  const vScrollTrackRef = useRef<HTMLDivElement>(null);
  const vScrollDragRef = useRef<{
    startClientY: number;
    origScrollTop: number;
    maxScroll: number;
    trackH: number;
    thumbPx: number;
  } | null>(null);

  const [canvasW, setCanvasW] = useState(640);
  const [viewportH, setViewportH] = useState(0);
  const [scrollTop, setScrollTop] = useState(0);
  const [dropActive, setDropActive] = useState(false);
  const [dragOverRowPath, setDragOverRowPath] = useState<string | null>(null);
  const [contextMenu, setContextMenu] = useState<ContextMenuState | null>(null);
  const [renamingGroupId, setRenamingGroupId] = useState<string | null>(null);
  const [renameDraft, setRenameDraft] = useState("");
  const [newGroupDraft, setNewGroupDraft] = useState("");
  const [addingGroup, setAddingGroup] = useState(false);
  const [addingSubgroupParentId, setAddingSubgroupParentId] = useState<string | null>(null);
  const [newSubgroupDraft, setNewSubgroupDraft] = useState("");
  const [focusedGroupId, setFocusedGroupId] = useState<string | null>(null);
  const [focusedBitKey, setFocusedBitKey] = useState<string | null>(null);

  const [markersPanelOpen, setMarkersPanelOpen] = useState(false);
  const [deltaPopoverOpen, setDeltaPopoverOpen] = useState(false);
  const [deltaLoading, setDeltaLoading] = useState(false);
  const [queriedDeltas, setQueriedDeltas] = useState<DeltaCycleEntry[] | null>(null);
  const [searchMode, setSearchMode] = useState<WaveSearchMode>("eq");
  const [searchQuery, setSearchQuery] = useState("");
  const [searchStatus, setSearchStatus] = useState<string | null>(null);
  const [arrowMode, setArrowMode] = useState(false);
  const [arrowStyle, setArrowStyle] = useState<WaveRelationStyle>("spline");
  const [pendingArrowAnchor, setPendingArrowAnchor] = useState<{
    signal: string;
    time: number;
  } | null>(null);

  const [rubberBand, setRubberBand] = useState<RubberBandState | null>(null);
  const [hoverIndicator, setHoverIndicator] = useState<HoverSnapIndicator | null>(null);
  const [spacePressed, setSpacePressed] = useState(false);
  const [isPanning, setIsPanning] = useState(false);

  const gestureRef = useRef<PointerGesture | null>(null);
  const camRef = useRef<{ start: number; end: number; initialized: boolean; rafId: number }>({
    start: 0,
    end: 100,
    initialized: false,
    rafId: 0,
  });

  const timescale = useMemo(
    () => resolveTimescale(waveform, workspace),
    [waveform, workspace],
  );
  const step = timescale.time_precision_step;

  const rows = waveform?.rows ?? [];
  const tStart = waveform?.t_start ?? 0;
  const tEnd = Math.max(tStart + step, waveform?.t_end ?? 100);
  const endMax = Math.max(20, waveform?.end_time ?? 100);
  const c1 = waveform?.cursor_primary ?? null;
  const c2 = waveform?.cursor_secondary ?? null;

  const deltaCycles: readonly DeltaCycleEntry[] = useMemo(
    () => queriedDeltas ?? waveform?.delta_cycles ?? [],
    [queriedDeltas, waveform?.delta_cycles],
  );

  // Clear stale queried deltas whenever C1 changes
  useEffect(() => {
    setQueriedDeltas(null);
  }, [c1, waveform?.rows]);

  const expandedSet = useMemo(() => new Set(expandedBuses), [expandedBuses]);

  const { displayRows, totalH } = useMemo(() => {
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

    const childGroupsMap = new Map<string | null, TraceGroup[]>();
    for (const grp of traceGroups) {
      const parentKey =
        grp.parentId && validGroupIds.has(grp.parentId) && grp.parentId !== grp.id
          ? grp.parentId
          : null;
      const list = childGroupsMap.get(parentKey) ?? [];
      list.push(grp);
      childGroupsMap.set(parentKey, list);
    }

    const countGroupDescendants = (gid: string, seen = new Set<string>()): number => {
      if (seen.has(gid)) return 0;
      seen.add(gid);
      let total = (groupedMap.get(gid) ?? []).length;
      for (const child of childGroupsMap.get(gid) ?? []) {
        total += countGroupDescendants(child.id, seen);
      }
      return total;
    };

    let curY = RULER_H;

    const pushSignalAndBits = (row: SignalTraceRow, rawIndex: number, depth: number) => {
      const cfg = traceSignalConfigs[row.path] ?? {};
      const isExpanded = row.width > 1 && expandedSet.has(row.path);
      const sigH = rowHeightForDisplayKind("signal", cfg);
      out.push({ kind: "signal", row, cfg, isExpanded, rawIndex, depth, height: sigH, y: curY });
      curY += sigH;
      if (isExpanded) {
        const maxBits = Math.min(row.width, 32);
        const bitH = rowHeightForDisplayKind("bit");
        for (let b = maxBits - 1; b >= 0; b--) {
          out.push({
            kind: "bit",
            parentPath: row.path,
            bitIndex: b,
            row: synthesizeBitRow(row, b),
            cfg,
            depth,
            height: bitH,
            y: curY,
          });
          curY += bitH;
        }
      }
    };

    const visitedGroups = new Set<string>();
    const visitGroup = (grp: TraceGroup, depth: number) => {
      if (visitedGroups.has(grp.id)) return;
      visitedGroups.add(grp.id);
      const members = groupedMap.get(grp.id) ?? [];
      const memberCount = countGroupDescendants(grp.id);
      const grpH = rowHeightForDisplayKind("group");
      out.push({ kind: "group", group: grp, memberCount, depth, height: grpH, y: curY });
      curY += grpH;
      if (!grp.collapsed) {
        for (const m of members) {
          pushSignalAndBits(m.row, m.rawIndex, depth + 1);
        }
        for (const child of childGroupsMap.get(grp.id) ?? []) {
          visitGroup(child, depth + 1);
        }
      }
    };

    for (const rootGrp of childGroupsMap.get(null) ?? []) {
      visitGroup(rootGrp, 0);
    }

    for (const u of ungrouped) {
      pushSignalAndBits(u.row, u.rawIndex, 0);
    }

    const total = Math.max(RULER_H + 36, curY + 8);
    return { displayRows: out, totalH: total };
  }, [rows, traceGroups, traceSignalConfigs, expandedSet]);

  useEffect(() => {
    const host = canvasHostRef.current;
    const grid = traceGridRef.current;
    if (!host && !grid) return;
    const measure = () => {
      if (host) {
        setCanvasW(Math.max(240, Math.floor(host.clientWidth || 640)));
      }
      if (grid) {
        const ch = Math.floor(grid.clientHeight || 0);
        setViewportH(ch);
        setScrollTop(Math.floor(grid.scrollTop || 0));
      }
    };
    measure();
    if (typeof ResizeObserver !== "undefined") {
      const ro = new ResizeObserver(measure);
      if (host) ro.observe(host);
      if (grid) ro.observe(grid);
      return () => ro.disconnect();
    }
    window.addEventListener("resize", measure);
    return () => window.removeEventListener("resize", measure);
  }, []);

  const effectiveCanvasH =
    viewportH > RULER_H + 16 ? Math.min(totalH, Math.ceil(viewportH)) : totalH;
  const maxScrollY = Math.max(0, totalH - effectiveCanvasH);
  const effectiveScrollTop = Math.max(0, Math.min(maxScrollY, scrollTop));
  const canScrollY = maxScrollY > 1;
  const vThumbHeightPct =
    totalH > 0 ? Math.max(8, Math.min(100, (effectiveCanvasH / totalH) * 100)) : 100;
  const vThumbTopPct =
    maxScrollY > 0
      ? Math.max(
          0,
          Math.min(100 - vThumbHeightPct, (effectiveScrollTop / maxScrollY) * (100 - vThumbHeightPct)),
        )
      : 0;

  const scrollVerticalTo = useCallback(
    (nextTop: number) => {
      const clamped = Math.max(0, Math.min(maxScrollY, Math.round(nextTop)));
      if (traceGridRef.current) {
        traceGridRef.current.scrollTop = clamped;
      }
      setScrollTop(clamped);
    },
    [maxScrollY],
  );

  // Clamp scrollTop when groups collapse or signals are removed
  useEffect(() => {
    if (scrollTop > maxScrollY) {
      scrollVerticalTo(maxScrollY);
    }
  }, [scrollTop, maxScrollY, scrollVerticalTo]);

  // Global dragend cleanup so drop highlights never stick on cancel
  useEffect(() => {
    const clearDrop = () => {
      setDropActive(false);
      setDragOverRowPath(null);
    };
    window.addEventListener("dragend", clearDrop);
    return () => window.removeEventListener("dragend", clearDrop);
  }, []);

  // Track Spacebar for Space+Drag panning
  useEffect(() => {
    const onKeyDown = (e: KeyboardEvent) => {
      if (e.code === "Space" && !isTypingElement(e.target)) {
        setSpacePressed(true);
      }
    };
    const onKeyUp = (e: KeyboardEvent) => {
      if (e.code === "Space") {
        setSpacePressed(false);
      }
    };
    const onBlur = () => setSpacePressed(false);
    window.addEventListener("keydown", onKeyDown);
    window.addEventListener("keyup", onKeyUp);
    window.addEventListener("blur", onBlur);
    return () => {
      window.removeEventListener("keydown", onKeyDown);
      window.removeEventListener("keyup", onKeyUp);
      window.removeEventListener("blur", onBlur);
    };
  }, []);

  const projection = useMemo(
    () => createTimelineProjection(tStart, tEnd, canvasW, waveTimeFolds),
    [tStart, tEnd, canvasW, waveTimeFolds],
  );

  const visibleSignalSet = useMemo(() => new Set(rows.map((r) => r.path)), [rows]);

  const effectiveRelations = useMemo(() => {
    const auto = showCausalArrows
      ? deriveCausalRelations(workspace?.last_evidence, lastActiveLoads, visibleSignalSet)
      : [];
    return [...auto, ...waveRelations];
  }, [showCausalArrows, workspace?.last_evidence, lastActiveLoads, visibleSignalSet, waveRelations]);

  const xToSnappedTime = useCallback(
    (localX: number) => {
      const raw = projection.xToTime(localX);
      return snapToTimescale(raw, step, 0, endMax);
    },
    [projection, step, endMax],
  );

  const timeToX = useCallback((t: number) => projection.timeToX(t), [projection]);

  const centerCursorAt = useCallback(
    (targetTime: number) => {
      const snapped = snapToTimescale(targetTime, step, 0, endMax);
      const span = Math.max(step * 4, tEnd - tStart);
      if (snapped < tStart || snapped > tEnd) {
        let ns = snapToTimescale(snapped - span / 2, step, 0, endMax);
        let ne = Math.min(endMax, ns + span);
        if (ne - ns < span && ne === endMax) {
          ns = snapToTimescale(Math.max(0, endMax - span), step, 0, endMax);
        }
        onFocusTime(ns, Math.max(ns + step, ne), snapped, c2);
      } else {
        onFocusTime(tStart, tEnd, snapped, c2);
      }
    },
    [step, endMax, tStart, tEnd, c2, onFocusTime],
  );

  const handleDropMarkerAt = useCallback(
    (rawTime: number) => {
      addWaveMarker(rawTime);
    },
    [addWaveMarker],
  );

  const handleJumpToMarker = useCallback(
    (m: WaveMarker) => {
      centerCursorAt(m.time);
    },
    [centerCursorAt],
  );

  const handleSearchStep = useCallback(
    (direction: "prev" | "next") => {
      const targetRow =
        rows.find((r) => r.path === selectedSignal) ?? rows[0] ?? null;
      if (!targetRow) {
        setSearchStatus("No trace");
        return;
      }
      if (!selectedSignal) {
        onSelectSignal(targetRow.path);
      }
      const fromT = c1 ?? (direction === "next" ? -1 : endMax + 1);
      const rowRadix: Radix = traceSignalConfigs[targetRow.path]?.radix ?? radix;
      const hit = findNextWaveMatch(
        targetRow,
        fromT,
        direction,
        searchMode,
        searchQuery,
        rowRadix,
      );
      if (!hit) {
        setSearchStatus("No match");
        return;
      }
      const snapped = snapToTimescale(hit.time, step, 0, endMax);
      setSearchStatus(`@ ${formatTimeWithUnit(snapped, timescale)}`);
      centerCursorAt(snapped);
    },
    [
      rows,
      selectedSignal,
      onSelectSignal,
      c1,
      endMax,
      traceSignalConfigs,
      radix,
      searchMode,
      searchQuery,
      step,
      timescale,
      centerCursorAt,
    ],
  );

  // Waveform keyboard shortcuts: ↑/↓/Home/End/PgUp/PgDn row navigation, ←/→ pan & ⇧←/⇧→ C1 step,
  // Enter/Space expand/collapse bus/group, Alt+↑/↓ reorder, G/⇧G group, ⌘F search, Shift+F10 menu,
  // M, A, [, ], Tab/⇧Tab/N, Ctrl+D, L, Delete/Backspace, 0–6 color.
  useEffect(() => {
    const scrollDisplayRowIntoView = (item: DisplayRow) => {
      const grid = traceGridRef.current;
      if (!grid) return;
      const viewH = grid.clientHeight || viewportH;
      if (viewH <= RULER_H + 8) return;
      const topBound = grid.scrollTop + RULER_H;
      const botBound = grid.scrollTop + viewH;
      let nextScroll: number | null = null;
      if (item.y < topBound) {
        nextScroll = Math.max(0, item.y - RULER_H);
      } else if (item.y + item.height > botBound) {
        nextScroll = Math.max(0, item.y + item.height - viewH);
      }
      if (nextScroll !== null) {
        grid.scrollTop = nextScroll;
        setScrollTop(Math.floor(nextScroll));
      }
    };

    const currentDisplayIdx = (): number => {
      if (focusedGroupId) {
        const gi = displayRows.findIndex(
          (d) => d.kind === "group" && d.group.id === focusedGroupId,
        );
        if (gi >= 0) return gi;
      }
      if (focusedBitKey) {
        const bi = displayRows.findIndex(
          (d) => d.kind === "bit" && `${d.parentPath}[${d.bitIndex}]` === focusedBitKey,
        );
        if (bi >= 0) return bi;
      }
      if (selectedSignal) {
        const si = displayRows.findIndex(
          (d) => d.kind === "signal" && d.row.path === selectedSignal,
        );
        if (si >= 0) return si;
      }
      return -1;
    };

    const focusDisplayRowAt = (idx: number) => {
      if (displayRows.length === 0) return;
      const clamped = Math.max(0, Math.min(displayRows.length - 1, idx));
      const item = displayRows[clamped];
      if (!item) return;
      if (item.kind === "group") {
        setFocusedGroupId(item.group.id);
        setFocusedBitKey(null);
      } else if (item.kind === "bit") {
        setFocusedGroupId(null);
        setFocusedBitKey(`${item.parentPath}[${item.bitIndex}]`);
        onSelectSignal(item.parentPath);
      } else {
        setFocusedGroupId(null);
        setFocusedBitKey(null);
        onSelectSignal(item.row.path);
      }
      scrollDisplayRowIntoView(item);
    };

    const onKeyDown = (e: KeyboardEvent) => {
      if (isTypingElement(e.target)) return;
      const lower = e.key.toLowerCase();
      const mod = e.metaKey || e.ctrlKey;
      const targetNode = e.target instanceof Node ? e.target : null;
      const insideWave =
        rootRef.current !== null &&
        (rootRef.current.contains(document.activeElement) ||
          (targetNode !== null && rootRef.current.contains(targetNode)));
      const waveCanHandleNav = insideWave || document.activeElement === document.body;

      // ⌘F / Ctrl+F inside svWave -> focus wave value/edge search box
      if (mod && !e.altKey && !e.shiftKey && lower === "f" && waveCanHandleNav) {
        const inp = rootRef.current?.querySelector<HTMLInputElement>(
          '[data-testid="wave-search-input"]',
        );
        if (inp) {
          e.preventDefault();
          inp.focus();
          inp.select();
          return;
        }
      }

      // Alt+↑ / Alt+↓ -> reorder selected signal up/down
      if (
        e.altKey &&
        !mod &&
        (e.key === "ArrowUp" || e.key === "ArrowDown") &&
        selectedSignal &&
        onReorderSignal &&
        waveCanHandleNav
      ) {
        if (rows.some((r) => r.path === selectedSignal)) {
          e.preventDefault();
          onReorderSignal(selectedSignal, e.key === "ArrowUp" ? -1 : 1);
          return;
        }
      }

      // ↑ / ↓ / Home / End / PageUp / PageDown -> navigate visible waveform rows (signals, bits, groups)
      if (
        !mod &&
        !e.altKey &&
        waveCanHandleNav &&
        displayRows.length > 0 &&
        (e.key === "ArrowDown" ||
          e.key === "ArrowUp" ||
          e.key === "Home" ||
          e.key === "End" ||
          e.key === "PageDown" ||
          e.key === "PageUp")
      ) {
        e.preventDefault();
        const cur = currentDisplayIdx();
        const pageStep = Math.max(4, Math.floor((viewportH || 280) / 30));
        if (e.key === "Home") {
          focusDisplayRowAt(0);
        } else if (e.key === "End") {
          focusDisplayRowAt(displayRows.length - 1);
        } else if (e.key === "PageDown") {
          focusDisplayRowAt(cur < 0 ? 0 : cur + pageStep);
        } else if (e.key === "PageUp") {
          focusDisplayRowAt(cur < 0 ? 0 : cur - pageStep);
        } else if (e.key === "ArrowDown") {
          focusDisplayRowAt(cur < 0 ? 0 : cur + 1);
        } else {
          focusDisplayRowAt(cur <= 0 ? 0 : cur - 1);
        }
        return;
      }

      // ← / → -> collapse/expand focused group, or Shift+←/→ step C1 by 1 tick, or pan timeline
      if (!mod && !e.altKey && waveCanHandleNav && (e.key === "ArrowLeft" || e.key === "ArrowRight")) {
        if (focusedGroupId) {
          const grp = traceGroups.find((g) => g.id === focusedGroupId);
          if (grp) {
            e.preventDefault();
            if (e.key === "ArrowLeft" && !grp.collapsed) {
              onToggleGroup?.(grp.id);
            } else if (e.key === "ArrowRight" && grp.collapsed) {
              onToggleGroup?.(grp.id);
            }
            return;
          }
        }
        e.preventDefault();
        const dir = e.key === "ArrowRight" ? 1 : -1;
        if (e.shiftKey) {
          const baseC1 = c1 ?? snapToTimescale(tStart, step, 0, endMax);
          const nextC1 = snapToTimescale(
            Math.max(0, Math.min(endMax, baseC1 + dir * step)),
            step,
            0,
            endMax,
          );
          onFocusTime(tStart, tEnd, nextC1, c2);
        } else {
          const span = Math.max(step, tEnd - tStart);
          const panDelta = Math.max(step, Math.round(span * 0.15)) * dir;
          let ns = snapToTimescale(Math.max(0, tStart + panDelta), step, 0, endMax);
          let ne = snapToTimescale(ns + span, step, 0, endMax);
          if (ne > endMax) {
            ne = endMax;
            ns = Math.max(0, snapToTimescale(ne - span, step, 0, endMax));
          }
          onFocusTime(ns, Math.max(ns + step, ne), c1, c2);
        }
        return;
      }

      // Enter -> expand/collapse focused group or multi-bit bus
      if (!mod && !e.altKey && e.key === "Enter" && waveCanHandleNav) {
        if (focusedGroupId) {
          e.preventDefault();
          onToggleGroup?.(focusedGroupId);
          return;
        }
        if (selectedSignal) {
          const srow = rows.find((r) => r.path === selectedSignal);
          if (srow && srow.width > 1 && onToggleExpandBus) {
            e.preventDefault();
            onToggleExpandBus(srow.path);
            return;
          }
        }
      }

      // G / Shift+G -> create new signal group or subgroup
      if (!mod && !e.altKey && lower === "g" && waveCanHandleNav && onCreateGroup) {
        e.preventDefault();
        if (e.shiftKey) {
          const parentId =
            focusedGroupId ??
            (selectedSignal ? (traceSignalConfigs[selectedSignal]?.groupId ?? null) : null);
          if (parentId) {
            setAddingSubgroupParentId(parentId);
            setNewSubgroupDraft("");
            return;
          }
        }
        setAddingGroup(true);
        setNewGroupDraft("");
        return;
      }

      // Shift+F10 or ContextMenu key -> open TraceContextMenu for selected signal
      if (
        ((e.shiftKey && e.key === "F10") || e.key === "ContextMenu") &&
        selectedSignal &&
        waveCanHandleNav
      ) {
        const srow = rows.find((r) => r.path === selectedSignal);
        if (srow) {
          e.preventDefault();
          const escapedSig =
            typeof CSS !== "undefined" && typeof CSS.escape === "function"
              ? CSS.escape(selectedSignal)
              : selectedSignal.replace(/["\\]/g, "\\$&");
          const rowEl = rootRef.current?.querySelector<HTMLElement>(
            `[data-testid="trace-row-${escapedSig}"]`,
          );
          const rect = rowEl?.getBoundingClientRect() ?? rootRef.current?.getBoundingClientRect();
          setContextMenu({
            path: srow.path,
            x: rect ? rect.left + Math.min(180, Math.max(24, rect.width * 0.5)) : 240,
            y: rect ? rect.top + Math.min(28, rect.height) : 200,
          });
          return;
        }
      }

      if (lower === "m" && !e.metaKey && !e.ctrlKey && !e.altKey) {
        e.preventDefault();
        const anchor = c1 ?? snapToTimescale((tStart + tEnd) / 2, step, 0, endMax);
        handleDropMarkerAt(anchor);
        return;
      }
      if (lower === "a" && !e.metaKey && !e.ctrlKey && !e.altKey && insideWave) {
        e.preventDefault();
        setArrowMode((v) => {
          if (v) setPendingArrowAnchor(null);
          return !v;
        });
        return;
      }
      if (e.key === "Escape" && (arrowMode || pendingArrowAnchor)) {
        setPendingArrowAnchor(null);
        setArrowMode(false);
        return;
      }
      if (e.key === "[" && !e.metaKey && !e.ctrlKey) {
        e.preventDefault();
        void zoomBack();
        return;
      }
      if (e.key === "]" && !e.metaKey && !e.ctrlKey) {
        e.preventDefault();
        void zoomForward();
        return;
      }
      if ((e.ctrlKey || e.metaKey) && lower === "d" && selectedSignal) {
        e.preventDefault();
        onRunCone(selectedSignal);
        return;
      }
      if (lower === "l" && !e.metaKey && !e.ctrlKey && !e.altKey && selectedSignal) {
        e.preventDefault();
        void runTraceLoads(selectedSignal);
        return;
      }
      if (
        (e.key === "Tab" || (lower === "n" && !e.metaKey && !e.ctrlKey && !e.altKey)) &&
        selectedSignal &&
        (e.key !== "Tab" || insideWave || document.activeElement === document.body)
      ) {
        const row = rows.find((r) => r.path === selectedSignal) ?? null;
        if (row) {
          e.preventDefault();
          const dir = e.shiftKey ? "prev" : "next";
          const fromT = c1 ?? (dir === "next" ? -1 : endMax + 1);
          const nextT = findAdjacentTransition(row, fromT, dir);
          if (nextT !== null) {
            centerCursorAt(nextT);
          }
        }
        return;
      }
      if ((e.key === "Delete" || e.key === "Backspace") && selectedSignal && insideWave) {
        if (rows.some((r) => r.path === selectedSignal)) {
          e.preventDefault();
          onRemoveSignal(selectedSignal);
        }
        return;
      }
      // VaporView-style keys 1-6 (and 0 for Default) recolor the selected signal on the fly
      if (
        !e.metaKey &&
        !e.ctrlKey &&
        !e.altKey &&
        selectedSignal &&
        onSetSignalConfig &&
        /^[0-6]$/.test(e.key)
      ) {
        const idx = Number(e.key);
        const preset = TRACE_COLOR_PRESETS[idx];
        if (preset) {
          e.preventDefault();
          onSetSignalConfig(selectedSignal, { color: preset.id });
        }
      }
    };
    window.addEventListener("keydown", onKeyDown);
    return () => window.removeEventListener("keydown", onKeyDown);
  }, [
    c1,
    c2,
    tStart,
    tEnd,
    step,
    endMax,
    viewportH,
    selectedSignal,
    focusedGroupId,
    focusedBitKey,
    rows,
    displayRows,
    traceGroups,
    traceSignalConfigs,
    handleDropMarkerAt,
    zoomBack,
    zoomForward,
    onFocusTime,
    onSelectSignal,
    onReorderSignal,
    onToggleExpandBus,
    onToggleGroup,
    onCreateGroup,
    onRunCone,
    runTraceLoads,
    centerCursorAt,
    onRemoveSignal,
    onSetSignalConfig,
    arrowMode,
    pendingArrowAnchor,
  ]);

  // Marching Mode: track right edge as live simulation advances
  const prevEndRef = useRef(endMax);
  useEffect(() => {
    if (!marchingMode || endMax <= prevEndRef.current) {
      prevEndRef.current = endMax;
      return;
    }
    const span = Math.max(20, tEnd - tStart);
    const nextStart = Math.max(0, endMax - span);
    prevEndRef.current = endMax;
    onFocusTime(nextStart, endMax, endMax, c2);
  }, [marchingMode, endMax, tStart, tEnd, c2, onFocusTime]);

  // Paint HiDPI Canvas with smooth GPU-friendly rAF camera lerp (ProMotion 60/120Hz safe;
  // snaps immediately under prefers-reduced-motion, active drag/pan, or jsdom).
  useEffect(() => {
    const canvas = canvasRef.current;
    if (!canvas) return;
    const cam = camRef.current;
    if (cam.rafId) {
      cancelAnimationFrame(cam.rafId);
      cam.rafId = 0;
    }

    const paint = (curStart: number, curEnd: number) => {
      renderWaveformCanvas({
        canvas,
        canvasW,
        totalH,
        scrollTop: effectiveScrollTop,
        viewportH,
        displayRows,
        annotations,
        markers: waveMarkers,
        assertions: assertionsReport?.items ?? [],
        powerReport,
        diffSpans: diffOverlay?.spans ?? [],
        showSvaOverlay,
        showUpfOverlay,
        showDiffOverlay,
        relations: effectiveRelations,
        timeFolds: waveTimeFolds,
        refClock,
        pendingRelationAnchor: pendingArrowAnchor,
        tStart: curStart,
        tEnd: curEnd,
        c1,
        c2,
        radix,
        theme,
        timescale,
        hover: hoverIndicator,
      });
    };

    const reducedMotion =
      typeof window !== "undefined" &&
      typeof window.matchMedia === "function" &&
      window.matchMedia("(prefers-reduced-motion: reduce)").matches;
    const isJsdom = typeof navigator !== "undefined" && /jsdom/i.test(navigator.userAgent);
    const spanChanged =
      cam.initialized &&
      (Math.abs(tStart - cam.start) > 0.05 || Math.abs(tEnd - cam.end) > 0.05);

    if (!cam.initialized || !spanChanged || reducedMotion || isJsdom || gestureRef.current !== null) {
      cam.start = tStart;
      cam.end = tEnd;
      cam.initialized = true;
      paint(tStart, tEnd);
      return;
    }

    const fromStart = cam.start;
    const fromEnd = cam.end;
    const durMs = 150;
    const t0 = performance.now();

    const stepFrame = (now: number) => {
      const u = Math.min(1, (now - t0) / durMs);
      const ease = 1 - Math.pow(1 - u, 3);
      cam.start = fromStart + (tStart - fromStart) * ease;
      cam.end = fromEnd + (tEnd - fromEnd) * ease;
      paint(cam.start, cam.end);
      if (u < 1) {
        cam.rafId = requestAnimationFrame(stepFrame);
      } else {
        cam.start = tStart;
        cam.end = tEnd;
        cam.rafId = 0;
      }
    };
    cam.rafId = requestAnimationFrame(stepFrame);
    return () => {
      if (cam.rafId) {
        cancelAnimationFrame(cam.rafId);
        cam.rafId = 0;
      }
    };
  }, [
    displayRows,
    annotations,
    waveMarkers,
    assertionsReport,
    powerReport,
    diffOverlay,
    showSvaOverlay,
    showUpfOverlay,
    showDiffOverlay,
    effectiveRelations,
    waveTimeFolds,
    refClock,
    pendingArrowAnchor,
    canvasW,
    totalH,
    effectiveScrollTop,
    viewportH,
    tStart,
    tEnd,
    c1,
    c2,
    radix,
    theme,
    timescale,
    hoverIndicator,
  ]);

  // Strict DnD handlers (ONLY allow SV++ signal/trace drags; never hijack Dockview!)
  const onContainerDragOver = (e: React.DragEvent) => {
    if (!hasAllowedWaveDndMime(e.dataTransfer)) return;
    e.preventDefault();
    setDropActive(true);
  };

  const onContainerDragLeave = (e: React.DragEvent) => {
    if (e.currentTarget.contains(e.relatedTarget as Node | null)) return;
    setDropActive(false);
    setDragOverRowPath(null);
  };

  const onContainerDrop = (e: React.DragEvent) => {
    if (!hasAllowedWaveDndMime(e.dataTransfer)) return;
    e.preventDefault();
    setDropActive(false);
    setDragOverRowPath(null);
    const reorderFrom = extractReorderPath(e.dataTransfer);
    if (reorderFrom) return;
    const dropped = extractDroppedSignals(e.dataTransfer);
    if (dropped.length > 0 && onAddSignals) {
      onAddSignals(dropped);
    }
  };

  // Canvas pointer & wheel gestures (supports horizontal pan via trackpad deltaX / Shift+Wheel,
  // and pointer-anchored vertical wheel/pinch zoom).
  const panWindowByDelta = useCallback(
    (deltaTime: number) => {
      const span = Math.max(step, tEnd - tStart);
      if (span >= endMax) return;
      let ns = tStart + deltaTime;
      if (ns < 0) ns = 0;
      if (ns + span > endMax) ns = Math.max(0, endMax - span);
      const snappedNs = snapToTimescale(ns, step, 0, Math.max(0, endMax - span));
      const snappedNe = Math.min(endMax, Math.max(snappedNs + step, snappedNs + span));
      onFocusTime(snappedNs, snappedNe, c1, c2);
    },
    [step, tStart, tEnd, endMax, c1, c2, onFocusTime],
  );

  const wheelHandlerRef = useRef<(e: WheelEvent) => void>(() => {});
  wheelHandlerRef.current = (e: WheelEvent) => {
    const canvas = canvasRef.current;
    if (!canvas) return;
    const absX = Math.abs(e.deltaX);
    const absY = Math.abs(e.deltaY);
    // 1) Horizontal two-finger pan or Shift+Wheel always pans timeline horizontally
    if (!e.ctrlKey && !e.metaKey && (e.shiftKey || (absX > absY && absX > 0))) {
      e.preventDefault();
      const deltaPx = absX > absY ? e.deltaX : e.deltaY;
      const span = Math.max(step, tEnd - tStart);
      const dt = (deltaPx / Math.max(1, canvasW)) * span;
      panWindowByDelta(dt);
      return;
    }
    if (absY === 0) return;
    // 2) When signals overflow vertically, plain vertical wheel scrolls the trace list;
    //    pinch / Ctrl+Wheel / Cmd+Wheel always zooms horizontally.
    const grid = traceGridRef.current;
    const hasVerticalOverflow =
      grid !== null && grid.scrollHeight > grid.clientHeight + 2 && maxScrollY > 1;
    if (!e.ctrlKey && !e.metaKey && hasVerticalOverflow) {
      e.preventDefault();
      scrollVerticalTo((grid?.scrollTop ?? effectiveScrollTop) + e.deltaY);
      return;
    }
    // 3) Zoom horizontally anchored at pointer time
    e.preventDefault();
    const rect = canvas.getBoundingClientRect();
    const anchor = xToSnappedTime(e.clientX - rect.left);
    const factor = e.deltaY < 0 ? 0.78 : 1.28;
    onZoomBy(factor, anchor);
  };

  useEffect(() => {
    const canvas = canvasRef.current;
    if (!canvas) return;
    const listener = (e: WheelEvent) => wheelHandlerRef.current(e);
    canvas.addEventListener("wheel", listener, { passive: false });
    return () => canvas.removeEventListener("wheel", listener);
  }, []);

  const hScrollTrackRef = useRef<HTMLDivElement>(null);
  const hScrollDragRef = useRef<{ startClientX: number; origStart: number; span: number; trackW: number } | null>(
    null,
  );

  const visibleSpan = Math.max(step, Math.min(endMax, tEnd - tStart));
  const isZoomedIn = visibleSpan < endMax - step * 0.5;
  const hThumbWidthPct = Math.max(6, Math.min(100, (visibleSpan / Math.max(1, endMax)) * 100));
  const maxStart = Math.max(0, endMax - visibleSpan);
  const hThumbLeftPct =
    maxStart > 0 ? Math.max(0, Math.min(100 - hThumbWidthPct, (tStart / maxStart) * (100 - hThumbWidthPct))) : 0;

  const panToStart = useCallback(
    (rawStart: number) => {
      const span = Math.max(step, Math.min(endMax, tEnd - tStart));
      const clamped = Math.max(0, Math.min(Math.max(0, endMax - span), rawStart));
      const snappedNs = snapToTimescale(clamped, step, 0, Math.max(0, endMax - step));
      const snappedNe = Math.min(endMax, Math.max(snappedNs + step, snappedNs + span));
      onFocusTime(snappedNs, snappedNe, c1, c2);
    },
    [step, endMax, tStart, tEnd, c1, c2, onFocusTime],
  );

  const onHScrollTrackMouseDown = (e: React.MouseEvent<HTMLDivElement>) => {
    if (e.button !== 0 || !isZoomedIn) return;
    const track = hScrollTrackRef.current;
    if (!track) return;
    const rect = track.getBoundingClientRect();
    if (rect.width <= 0) return;
    const frac = Math.max(0, Math.min(1, (e.clientX - rect.left) / rect.width));
    const targetCenter = frac * endMax;
    panToStart(targetCenter - visibleSpan / 2);
  };

  const onHScrollThumbMouseDown = (e: React.MouseEvent<HTMLDivElement>) => {
    if (e.button !== 0 || !isZoomedIn) return;
    e.preventDefault();
    e.stopPropagation();
    const track = hScrollTrackRef.current;
    const trackW = track ? Math.max(1, track.getBoundingClientRect().width) : 200;
    hScrollDragRef.current = {
      startClientX: e.clientX,
      origStart: tStart,
      span: visibleSpan,
      trackW,
    };
    const onMove = (ev: MouseEvent) => {
      const drag = hScrollDragRef.current;
      if (!drag) return;
      const dx = ev.clientX - drag.startClientX;
      const thumbPx = (hThumbWidthPct / 100) * drag.trackW;
      const travelPx = Math.max(1, drag.trackW - thumbPx);
      const dt = (dx / travelPx) * Math.max(0, endMax - drag.span);
      panToStart(drag.origStart + dt);
    };
    const onUp = () => {
      hScrollDragRef.current = null;
      window.removeEventListener("mousemove", onMove);
      window.removeEventListener("mouseup", onUp);
    };
    window.addEventListener("mousemove", onMove);
    window.addEventListener("mouseup", onUp);
  };

  const onVScrollTrackMouseDown = (e: React.MouseEvent<HTMLDivElement>) => {
    if (e.button !== 0 || !canScrollY) return;
    const track = vScrollTrackRef.current;
    if (!track) return;
    const rect = track.getBoundingClientRect();
    if (rect.height <= 0) return;
    const frac = Math.max(0, Math.min(1, (e.clientY - rect.top) / rect.height));
    scrollVerticalTo(frac * totalH - effectiveCanvasH / 2);
  };

  const onVScrollThumbMouseDown = (e: React.MouseEvent<HTMLDivElement>) => {
    if (e.button !== 0 || !canScrollY) return;
    e.preventDefault();
    e.stopPropagation();
    const track = vScrollTrackRef.current;
    const trackH = track ? Math.max(1, track.getBoundingClientRect().height) : 200;
    const thumbPx = (vThumbHeightPct / 100) * trackH;
    vScrollDragRef.current = {
      startClientY: e.clientY,
      origScrollTop: effectiveScrollTop,
      maxScroll: maxScrollY,
      trackH,
      thumbPx,
    };
    const onMove = (ev: MouseEvent) => {
      const drag = vScrollDragRef.current;
      if (!drag) return;
      const dy = ev.clientY - drag.startClientY;
      const travelPx = Math.max(1, drag.trackH - drag.thumbPx);
      scrollVerticalTo(drag.origScrollTop + (dy / travelPx) * drag.maxScroll);
    };
    const onUp = () => {
      vScrollDragRef.current = null;
      window.removeEventListener("mousemove", onMove);
      window.removeEventListener("mouseup", onUp);
    };
    window.addEventListener("mousemove", onMove);
    window.addEventListener("mouseup", onUp);
  };

  const localYToContentY = (localY: number) =>
    localY < RULER_H ? localY : localY + effectiveScrollTop;

  const computePointerTime = (localX: number, localY: number) => {
    const hoveredRow = findDisplayRowAtY(displayRows, localYToContentY(localY));
    const sigRow =
      hoveredRow && (hoveredRow.kind === "signal" || hoveredRow.kind === "bit")
        ? hoveredRow.row
        : null;
    if (snapToEdge && sigRow) {
      const snapped = findMagneticEdgeTime(
        localX,
        sigRow,
        tStart,
        tEnd,
        canvasW,
        step,
        0,
        endMax,
        8,
      );
      return {
        time: snapped.time,
        snappedToEdge: snapped.snappedToEdge,
        sigRow,
        rowY: hoveredRow ? hoveredRow.y : null,
        rowH: hoveredRow ? hoveredRow.height : null,
      };
    }
    return {
      time: xToSnappedTime(localX),
      snappedToEdge: false,
      sigRow,
      rowY: hoveredRow ? hoveredRow.y : null,
      rowH: hoveredRow ? hoveredRow.height : null,
    };
  };

  const onMouseDown = (e: React.MouseEvent<HTMLCanvasElement>) => {
    if (e.button === 2) return;
    const rect = e.currentTarget.getBoundingClientRect();
    const localX = Math.max(0, Math.min(canvasW, e.clientX - rect.left));
    const localY = e.clientY - rect.top;

    // Middle-button OR Space+Left-Click initiates smooth Pan
    if (e.button === 1 || (e.button === 0 && spacePressed)) {
      e.preventDefault();
      setIsPanning(true);
      gestureRef.current = {
        mode: "pan",
        startClientX: e.clientX,
        origStart: tStart,
        origEnd: tEnd,
        moved: false,
      };
      return;
    }

    if (e.button === 0) {
      const hoveredRow = findDisplayRowAtY(displayRows, localYToContentY(localY));
      const startRow =
        hoveredRow && (hoveredRow.kind === "signal" || hoveredRow.kind === "bit")
          ? hoveredRow.row
          : null;
      gestureRef.current = {
        mode: "zoom",
        startX: localX,
        curX: localX,
        startClientX: e.clientX,
        startRow,
        moved: false,
      };
    }
  };

  const onMouseMove = (e: React.MouseEvent<HTMLCanvasElement>) => {
    const rect = e.currentTarget.getBoundingClientRect();
    const localX = Math.max(0, Math.min(canvasW, e.clientX - rect.left));
    const localY = e.clientY - rect.top;
    const gesture = gestureRef.current;

    if (!gesture) {
      const info = computePointerTime(localX, localY);
      setHoverIndicator({
        time: info.time,
        snappedToEdge: info.snappedToEdge,
        rowY: info.rowY,
        rowH: info.rowH,
      });
      return;
    }

    if (gesture.mode === "pan") {
      const dx = e.clientX - gesture.startClientX;
      if (Math.abs(dx) >= 3) gesture.moved = true;
      if (!gesture.moved) return;
      const span = gesture.origEnd - gesture.origStart;
      const dt = (-dx / Math.max(1, canvasW)) * span;
      let ns = snapToTimescale(gesture.origStart + dt, step, 0, Math.max(0, endMax - span));
      let ne = ns + span;
      if (ne > endMax) {
        ne = endMax;
        ns = snapToTimescale(Math.max(0, endMax - span), step, 0, endMax);
      }
      onFocusTime(ns, Math.max(ns + step, ne), c1, c2);
      return;
    }

    // Left-drag rubber-band zoom
    const dx = localX - gesture.startX;
    gesture.curX = localX;
    if (Math.abs(dx) >= 5) {
      gesture.moved = true;
    }
    if (gesture.moved) {
      const leftPx = Math.min(gesture.startX, localX);
      const rightPx = Math.max(gesture.startX, localX);
      const t0 = xToSnappedTime(leftPx);
      const t1 = Math.max(t0 + step, xToSnappedTime(rightPx));
      setRubberBand({
        startX: gesture.startX,
        curX: localX,
        leftPx,
        widthPx: Math.max(2, rightPx - leftPx),
        direction: dx >= 0 ? "ltr" : "rtl",
        t0,
        t1,
      });
    }
  };

  const finishGesture = (e: React.MouseEvent<HTMLCanvasElement> | null) => {
    const gesture = gestureRef.current;
    gestureRef.current = null;
    setIsPanning(false);
    setRubberBand(null);
    if (!gesture) return;

    if (gesture.mode === "pan") return;

    if (!gesture.moved && e) {
      // Single click (< 5px drag)
      const rect = e.currentTarget.getBoundingClientRect();
      const localX = Math.max(0, Math.min(canvasW, e.clientX - rect.left));
      const localY = e.clientY - rect.top;

      // Clicking a fold pill in the ruler unfolds that dead-zone break
      if (localY <= RULER_H && projection.visibleFolds.length > 0) {
        const hitFold = projection.visibleFolds.find(
          (vf) => localX >= vf.x0 - 4 && localX <= vf.x1 + 4,
        );
        if (hitFold) {
          removeTimeFold(hitFold.fold.id);
          return;
        }
      }

      const info = computePointerTime(localX, localY);

      // Interactive WaveDrom Arrow Mode: click 1 = source anchor, click 2 = target anchor
      if (arrowMode && info.sigRow) {
        if (!pendingArrowAnchor) {
          setPendingArrowAnchor({ signal: info.sigRow.path, time: info.time });
        } else {
          addWaveRelation({
            fromSignal: pendingArrowAnchor.signal,
            fromTime: pendingArrowAnchor.time,
            toSignal: info.sigRow.path,
            toTime: info.time,
            style: arrowStyle,
            color: "indigo",
            source: "manual",
          });
          setPendingArrowAnchor(null);
        }
        return;
      }

      if (e.shiftKey) {
        onFocusTime(tStart, tEnd, c1, info.time);
      } else {
        onFocusTime(tStart, tEnd, info.time, c2);
      }
      return;
    }

    if (gesture.moved) {
      const dx = gesture.curX - gesture.startX;
      if (dx <= -5) {
        // Right-to-left drag -> VCS / Verdi Zoom Full [0, endMax]
        void fitAll();
      } else if (dx >= 5) {
        // Left-to-right drag -> Zoom into [t0, t1] (pushing onto zoom history stack)
        const leftPx = Math.min(gesture.startX, gesture.curX);
        const rightPx = Math.max(gesture.startX, gesture.curX);
        const t0 = xToSnappedTime(leftPx);
        const t1 = Math.max(t0 + step, xToSnappedTime(rightPx));
        void zoomToWindow(t0, t1);
      }
    }
  };

  const onCanvasDoubleClick = (e: React.MouseEvent<HTMLCanvasElement>) => {
    const rect = e.currentTarget.getBoundingClientRect();
    const localY = e.clientY - rect.top;
    const localX = Math.max(0, Math.min(canvasW, e.clientX - rect.left));
    if (localY <= RULER_H) {
      const snappedT = xToSnappedTime(localX);
      handleDropMarkerAt(snappedT);
      return;
    }
    const drow = findDisplayRowAtY(displayRows, localYToContentY(localY));
    if (drow && (drow.kind === "signal" || drow.kind === "bit")) {
      const info = computePointerTime(localX, localY);
      const targetPath = drow.kind === "bit" ? drow.parentPath : drow.row.path;
      onSelectSignal(targetPath);
      onFocusTime(tStart, tEnd, info.time, c2);
      openDockPanel("source");
      void storeRunCone(targetPath, info.time);
    }
  };

  const openContextMenuFor = (e: React.MouseEvent, path: string) => {
    e.preventDefault();
    e.stopPropagation();
    onSelectSignal(path);
    setContextMenu({ x: e.clientX, y: e.clientY, path });
  };

  const handleToggleDeltaPopover = async () => {
    if (deltaPopoverOpen) {
      setDeltaPopoverOpen(false);
      return;
    }
    setDeltaPopoverOpen(true);
    setDeltaLoading(true);
    try {
      const res = await backend.getDeltaCycles(
        c1 ?? endMax,
        rows.map((r) => r.path),
      );
      setQueriedDeltas(res.transitions);
    } catch {
      // Keep waveform.delta_cycles fallback
    } finally {
      setDeltaLoading(false);
    }
  };

  const ctxRow = contextMenu ? rows.find((r) => r.path === contextMenu.path) ?? null : null;
  const ctxCfg: TraceSignalConfig = contextMenu ? (traceSignalConfigs[contextMenu.path] ?? {}) : {};
  const ctxExpanded = ctxRow ? ctxRow.width > 1 && expandedSet.has(ctxRow.path) : false;

  const hoverLeftPx =
    hoverIndicator && hoverIndicator.time >= tStart && hoverIndicator.time <= tEnd
      ? Math.max(24, Math.min(canvasW - 44, timeToX(hoverIndicator.time)))
      : null;

  const rubberDt = rubberBand
    ? formatDeltaAndFreq(Math.abs(rubberBand.t1 - rubberBand.t0), timescale)
    : null;

  return (
    <div
      ref={rootRef}
      tabIndex={-1}
      className={`trace-wrap ${dropActive ? "trace-drop-active" : ""}`}
      data-testid="trace-view"
      data-drop-active={dropActive ? "true" : "false"}
      data-t-start={String(tStart)}
      data-t-end={String(tEnd)}
      data-c1={c1 !== null ? String(c1) : ""}
      data-c2={c2 !== null ? String(c2) : ""}
      data-precision-step={String(step)}
      data-time-unit={timescale.time_unit_label}
      data-timescale-str={timescale.timescale_str}
      data-sva-overlay={showSvaOverlay ? "true" : "false"}
      data-upf-overlay={showUpfOverlay ? "true" : "false"}
      data-diff-overlay={showDiffOverlay ? "true" : "false"}
      data-marching={marchingMode ? "true" : "false"}
      data-relation-count={String(effectiveRelations.length)}
      data-fold-count={String(waveTimeFolds.length)}
      data-ref-clock={refClock?.signal ?? ""}
      onDragOver={onContainerDragOver}
      onDragLeave={onContainerDragLeave}
      onDrop={onContainerDrop}
    >
      {dropActive && (
        <div className="trace-drop-banner small strong" data-testid="trace-drop-indicator">
          Drop signal or scope to add to Waveform
        </div>
      )}

      {/* VCS / Verdi Waveform Toolbar */}
      <WaveformToolbar
        timescale={timescale}
        c1={c1}
        c2={c2}
        selectedSignal={selectedSignal}
        canZoomBack={zoomHistoryIndex > 0}
        canZoomFwd={zoomHistoryIndex >= 0 && zoomHistoryIndex < zoomHistory.length - 1}
        snapToEdge={snapToEdge}
        markerCount={waveMarkers.length}
        markersPanelOpen={markersPanelOpen}
        deltaCycles={deltaCycles}
        deltaPopoverOpen={deltaPopoverOpen}
        deltaLoading={deltaLoading}
        searchMode={searchMode}
        searchQuery={searchQuery}
        searchStatus={searchStatus}
        arrowMode={arrowMode}
        arrowStyle={arrowStyle}
        relationCount={waveRelations.length}
        showCausalArrows={showCausalArrows}
        foldCount={waveTimeFolds.length}
        refClockLabel={refClock?.signal ?? null}
        onZoomBack={() => void zoomBack()}
        onZoomFwd={() => void zoomForward()}
        onZoomFit={() => void fitAll()}
        onToggleSnapToEdge={() => setSnapToEdge(!snapToEdge)}
        onAddMarker={() => {
          const anchor = c1 ?? snapToTimescale((tStart + tEnd) / 2, step, 0, endMax);
          handleDropMarkerAt(anchor);
        }}
        onToggleMarkersPanel={() => setMarkersPanelOpen((v) => !v)}
        onToggleDeltaPopover={() => void handleToggleDeltaPopover()}
        onCloseDeltaPopover={() => setDeltaPopoverOpen(false)}
        onToggleArrowMode={() => {
          setArrowMode((v) => {
            if (v) setPendingArrowAnchor(null);
            return !v;
          });
        }}
        onArrowStyleChange={(st) => setArrowStyle(st)}
        onClearRelations={() => {
          setPendingArrowAnchor(null);
          clearWaveRelations();
        }}
        onToggleCausalArrows={() => setShowCausalArrows(!showCausalArrows)}
        onFoldCursors={() => {
          if (c1 !== null && c2 !== null && c1 !== c2) {
            addTimeFold(Math.min(c1, c2), Math.max(c1, c2));
          }
        }}
        onClearFolds={() => clearTimeFolds()}
        onClearRefClock={() => setRefClock(null)}
        onJumpSourceLoc={(loc) => {
          const idx = loc.lastIndexOf(":");
          if (idx > 0) {
            const file = loc.slice(0, idx);
            const ln = Number(loc.slice(idx + 1));
            if (Number.isFinite(ln) && ln > 0) {
              void focusSource(file, ln);
            }
          }
        }}
        onSearchModeChange={(m) => {
          setSearchMode(m);
          setSearchStatus(null);
        }}
        onSearchQueryChange={(q) => {
          setSearchQuery(q);
          setSearchStatus(null);
        }}
        onSearchStep={handleSearchStep}
      />

      {/* svDiff Golden-vs-Actual Mismatch Strip (sorted by earliest T_div) */}
      {showDiffOverlay && diffOverlay && diffOverlay.spans.length > 0 && (
        <div className="wave-diff-strip small mono" data-testid="wave-diff-strip">
          <span className="strong" style={{ color: "#ef4444" }}>
            svDiff: {diffOverlay.mismatch_count} mismatch
            {diffOverlay.mismatch_count === 1 ? "" : "es"}
            {diffOverlay.first_divergence_time !== null
              ? ` (T_div=${formatTimeWithUnit(diffOverlay.first_divergence_time, timescale)})`
              : ""}
          </span>
          <div className="wave-diff-chips">
            {diffOverlay.spans.slice(0, 6).map((sp, idx) => (
              <button
                key={`${sp.signal}-${sp.t_start}-${idx}`}
                type="button"
                className="wave-tb-btn mono"
                data-testid={`wave-diff-span-${idx}`}
                title={`Snap C1=${sp.t_start}, C2=${sp.t_end} (ref=${sp.ref_value} vs dut=${sp.dut_value})`}
                onClick={() => {
                  onSelectSignal(sp.signal);
                  const pad = Math.max(10, sp.t_end - sp.t_start);
                  const ns = Math.max(0, sp.t_start - pad);
                  const ne = Math.min(endMax, Math.max(ns + 20, sp.t_end + pad));
                  onFocusTime(ns, ne, sp.t_start, sp.t_end);
                }}
              >
                ≠ {sp.signal.split(".").pop()} @{formatTimeWithUnit(sp.t_start, timescale)}
              </button>
            ))}
          </div>
          <span className="spacer" />
          <button
            type="button"
            className="wave-tb-btn"
            data-testid="wave-diff-clear-btn"
            onClick={() => void clearDiffOverlay()}
          >
            Clear Diff
          </button>
        </div>
      )}

      {/* Compact Named Markers Strip / Panel */}
      {markersPanelOpen && (
        <MarkersPanel
          markers={waveMarkers}
          c1={c1}
          timescale={timescale}
          onJumpToMarker={handleJumpToMarker}
          onAddMarkerAtC1={() => {
            const anchor = c1 ?? snapToTimescale((tStart + tEnd) / 2, step, 0, endMax);
            handleDropMarkerAt(anchor);
          }}
          onRenameMarker={renameWaveMarker}
          onRecolorMarker={recolorWaveMarker}
          onDeleteMarker={deleteWaveMarker}
          onClose={() => setMarkersPanelOpen(false)}
        />
      )}

      {/* High-Contrast Timeline Annotations */}
      {annotations.length > 0 && (
        <div className="trace-overlay-row" role="region" aria-label="Timeline annotations">
          <span className="trace-overlay-label">Annotations:</span>
          {annotations.map((ann) => (
            <button
              key={ann.id}
              type="button"
              className={`ann-chip ${ann.severity === "error" ? "ann-danger" : ann.severity === "warning" ? "ann-warn" : ""}`}
              title={`Jump to ${formatTimeWithUnit(ann.time, timescale)}${ann.signal_path ? ` (${ann.signal_path})` : ""}`}
              onClick={() => {
                const span = Math.max(30, tEnd - tStart);
                const ns = snapToTimescale(Math.max(0, ann.time - Math.floor(span / 4)), step, 0, endMax);
                const ne = Math.min(endMax, Math.max(ns + 20, ns + span));
                onFocusTime(ns, ne, snapToTimescale(ann.time, step, 0, endMax), c2);
                if (ann.signal_path) onSelectSignal(ann.signal_path);
              }}
            >
              {formatTimeWithUnit(ann.time, timescale)} · {ann.label}
            </button>
          ))}
        </div>
      )}

      <div className="trace-body-row">
        <div
          className="trace-grid"
          ref={traceGridRef}
          data-testid="trace-grid"
          onScroll={(e) => {
            const el = e.currentTarget;
            setScrollTop(Math.floor(el.scrollTop));
            if (el.clientHeight > 0 && Math.floor(el.clientHeight) !== viewportH) {
              setViewportH(Math.floor(el.clientHeight));
            }
          }}
        >
          {/* Clean Signal Gutter (ZERO noisy C/X/↑/↓/× inline buttons!) */}
          <div className="trace-labels" aria-label="Watched signals" style={{ minHeight: totalH }}>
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
                +G
              </button>
            )}
            <span>@ C1</span>
          </div>

          {displayRows.length === 0 ? (
            <p className="empty small">Drag signals or scopes from Design Explorer.</p>
          ) : (
            displayRows.map((drow) => {
              if (drow.kind === "group") {
                const { group, memberCount } = drow;
                const depth = drow.depth ?? 0;
                const isRenaming = renamingGroupId === group.id;
                const isAddingSub = addingSubgroupParentId === group.id;
                const grpHex = colorHexForPreset(group.color);
                return (
                  <div
                    key={`grp-${group.id}`}
                    className={`trace-group-row ${depth > 0 ? "trace-subgroup-row" : ""} ${focusedGroupId === group.id ? "is-kbd-focused" : ""}`}
                    style={{
                      height: drow.height,
                      paddingLeft: `${6 + depth * 14}px`,
                      ...(grpHex ? { borderLeft: `3px solid ${grpHex}` } : {}),
                    }}
                    data-testid={`trace-group-${group.id}`}
                    data-group-depth={String(depth)}
                    data-kbd-focused={focusedGroupId === group.id ? "true" : "false"}
                    onDragOver={(e) => {
                      if (!hasAllowedWaveDndMime(e.dataTransfer)) return;
                      e.preventDefault();
                      e.stopPropagation();
                    }}
                    onDrop={(e) => {
                      if (!hasAllowedWaveDndMime(e.dataTransfer)) return;
                      e.preventDefault();
                      e.stopPropagation();
                      setDropActive(false);
                      const reorderFrom = extractReorderPath(e.dataTransfer);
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
                    ) : isAddingSub ? (
                      <form
                        className="trace-group-inline-form"
                        onSubmit={(e) => {
                          e.preventDefault();
                          const nm = newSubgroupDraft.trim();
                          if (nm && onCreateGroup) {
                            onCreateGroup(nm, undefined, group.id);
                          }
                          setNewSubgroupDraft("");
                          setAddingSubgroupParentId(null);
                        }}
                      >
                        <input
                          className="trace-group-input small"
                          aria-label={`New subgroup under ${group.name}`}
                          placeholder="Subgroup name…"
                          autoFocus
                          value={newSubgroupDraft}
                          onChange={(e) => setNewSubgroupDraft(e.target.value)}
                          onKeyDown={(e) => {
                            if (e.key === "Escape") {
                              setAddingSubgroupParentId(null);
                              setNewSubgroupDraft("");
                            }
                          }}
                        />
                        <button type="submit" className="icon-tiny" aria-label="Create subgroup">
                          ✓
                        </button>
                      </form>
                    ) : (
                      <span
                        className="strong ellipsis small"
                        title={group.name}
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
                      aria-label={`Add subgroup to ${group.name}`}
                      data-testid={`trace-add-subgroup-${group.id}`}
                      title="Add nested subgroup"
                      onClick={() => {
                        setAddingSubgroupParentId(group.id);
                        setNewSubgroupDraft("");
                      }}
                    >
                      +S
                    </button>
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
                const depth = drow.depth ?? 0;
                return (
                  <div
                    key={bitRow.path}
                    className="trace-label-row trace-bit-row"
                    style={{ height: drow.height, paddingLeft: `${10 + depth * 10}px` }}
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

              const { row, cfg, isExpanded } = drow;
              const depth = drow.depth ?? 0;
              const rowRadix: Radix = cfg.radix ?? radix;
              const customHex = colorHexForPreset(cfg.color);
              const modeTag =
                cfg.displayMode === "analog"
                  ? "step"
                  : cfg.displayMode === "analog_linear"
                    ? "lin"
                    : null;

              return (
                <div
                  key={row.path}
                  draggable
                  style={{
                    height: drow.height,
                    ...(depth > 0 ? { paddingLeft: `${6 + depth * 10}px` } : {}),
                  }}
                  data-testid={`trace-row-${row.path}`}
                  data-radix={rowRadix}
                  data-display-mode={cfg.displayMode ?? "digital"}
                  data-color={cfg.color ?? "default"}
                  data-row-height={cfg.rowHeight ?? "normal"}
                  className={`trace-label-row ${row.in_cone ? "causal-sig" : ""} ${selectedSignal === row.path ? "selected-sig" : ""} ${dragOverRowPath === row.path ? "drag-over-row" : ""}`}
                  onDragStart={(e) => {
                    try {
                      e.dataTransfer.setData(DND_WAVE_TRACE_MIME, row.path);
                      e.dataTransfer.setData(DND_REORDER_MIME, row.path);
                      e.dataTransfer.effectAllowed = "move";
                    } catch {
                      // jsdom fallback
                    }
                  }}
                  onDragOver={(e) => {
                    if (!hasAllowedWaveDndMime(e.dataTransfer)) return;
                    e.preventDefault();
                    setDragOverRowPath(row.path);
                  }}
                  onDrop={(e) => {
                    if (!hasAllowedWaveDndMime(e.dataTransfer)) return;
                    e.preventDefault();
                    e.stopPropagation();
                    setDropActive(false);
                    setDragOverRowPath(null);
                    const fromPath = extractReorderPath(e.dataTransfer);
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
                    <span className="trace-drag-grip" aria-hidden="true">
                      ⋮
                    </span>
                  )}

                  {customHex && (
                    <span
                      className="trace-color-dot"
                      style={{ backgroundColor: customHex }}
                      aria-hidden="true"
                    />
                  )}

                  <span
                    className="trace-sig-name mono ellipsis"
                    title={`${row.path} — Right-click for Radix, Analog, Driver Cone, X-Origin, Force`}
                  >
                    {row.name}
                    {row.width > 1 && <span className="muted">[{row.width - 1}:0]</span>}
                  </span>

                  {modeTag && (
                    <span className="trace-mode-tag mono" title={`Analog (${modeTag})`}>
                      {modeTag}
                    </span>
                  )}

                  <span
                    className={`trace-sig-val mono ${row.has_x_at_c1 ? "val-x" : row.has_z_at_c1 ? "val-z" : ""}`}
                    data-testid={`trace-val-${row.path}`}
                  >
                    {formatC1Value(row, rowRadix)}
                  </span>
                </div>
              );
            })
          )}
        </div>

        {/* Interactive Waveform Canvas + Marker Ruler Flags + Rubber-Band Zoom Overlay */}
        <div
          className={`trace-canvas-host ${isPanning || spacePressed ? "panning" : ""}`}
          ref={canvasHostRef}
          style={{ height: totalH }}
        >
          <div className="trace-canvas-sticky" style={{ height: effectiveCanvasH }}>
            <MarkerRulerFlags
              markers={waveMarkers}
              tStart={tStart}
              tEnd={tEnd}
              canvasW={canvasW}
              timescale={timescale}
              onJumpToMarker={handleJumpToMarker}
            />

            {hoverLeftPx !== null && hoverIndicator && !rubberBand && (
              <div
                className={`wave-hover-badge mono ${hoverIndicator.snappedToEdge ? "snapped" : ""}`}
                style={{ left: hoverLeftPx }}
              >
                {hoverIndicator.snappedToEdge ? "◆ " : ""}
                {formatTimeWithUnit(hoverIndicator.time, timescale)}
              </div>
            )}

            {rubberBand && rubberDt && (
              <div
                className="wave-zoom-box wave-rubberband"
                data-testid="wave-zoom-box"
                data-direction={rubberBand.direction}
                data-t0={String(rubberBand.t0)}
                data-t1={String(rubberBand.t1)}
                style={{
                  left: `${rubberBand.leftPx}px`,
                  width: `${rubberBand.widthPx}px`,
                }}
              >
                <div className="wave-zoom-tooltip mono">
                  {rubberBand.direction === "rtl"
                    ? "← Release to Zoom Full"
                    : `[${formatTimeWithUnit(rubberBand.t0, timescale)} .. ${formatTimeWithUnit(rubberBand.t1, timescale)}] · Δt=${rubberDt.deltaText}`}
                </div>
              </div>
            )}

            <canvas
              ref={canvasRef}
              data-testid="wave-canvas"
              data-t-start={String(tStart)}
              data-t-end={String(tEnd)}
              data-c1={c1 !== null ? String(c1) : ""}
              data-c2={c2 !== null ? String(c2) : ""}
              data-precision-step={String(step)}
              data-time-unit={timescale.time_unit_label}
              data-timescale-str={timescale.timescale_str}
              data-scroll-top={String(effectiveScrollTop)}
              data-total-h={String(totalH)}
              style={{ width: canvasW, height: effectiveCanvasH, display: "block" }}
              aria-label="4-state waveform canvas"
              onMouseDown={onMouseDown}
              onMouseMove={onMouseMove}
              onMouseUp={(e) => finishGesture(e)}
              onDoubleClick={onCanvasDoubleClick}
              onContextMenu={(e) => {
                const rect = e.currentTarget.getBoundingClientRect();
                const y = localYToContentY(e.clientY - rect.top);
                const drow = findDisplayRowAtY(displayRows, y);
                if (drow && drow.kind === "signal") {
                  openContextMenuFor(e, drow.row.path);
                }
              }}
              onMouseLeave={() => {
                setHoverIndicator(null);
                if (gestureRef.current) {
                  finishGesture(null);
                }
              }}
            />
          </div>
        </div>
        </div>

        {/* Always-Visible EDA Vertical Scrollbar (works even when macOS hides overlay scrollbars) */}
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
            onClick={() => scrollVerticalTo(effectiveScrollTop - Math.max(60, effectiveCanvasH * 0.4))}
            title="Scroll signals up"
          >
            ▲
          </button>
          <div
            ref={vScrollTrackRef}
            className={`wave-vscroll-track ${canScrollY ? "scrollable" : "full"}`}
            data-testid="wave-vscroll-track"
            role="scrollbar"
            aria-orientation="vertical"
            aria-valuemin={0}
            aria-valuemax={maxScrollY}
            aria-valuenow={effectiveScrollTop}
            onMouseDown={onVScrollTrackMouseDown}
          >
            <div
              className="wave-vscroll-thumb"
              data-testid="wave-vscroll-thumb"
              style={{
                top: `${vThumbTopPct}%`,
                height: `${vThumbHeightPct}%`,
              }}
              onMouseDown={onVScrollThumbMouseDown}
              title={
                canScrollY
                  ? `Showing ${effectiveCanvasH}px of ${totalH}px (${displayRows.length} rows)`
                  : `All ${displayRows.length} rows visible`
              }
            />
          </div>
          <button
            type="button"
            className="wave-vscroll-btn"
            data-testid="wave-vscroll-down"
            aria-label="Scroll signals down"
            disabled={!canScrollY || effectiveScrollTop >= maxScrollY}
            onClick={() => scrollVerticalTo(effectiveScrollTop + Math.max(60, effectiveCanvasH * 0.4))}
            title="Scroll signals down"
          >
            ▼
          </button>
        </div>
      </div>

      {/* Portal Right-Click Trace Context Menu (z-index: 10000, never occluded!) */}
      {contextMenu && ctxRow && (
        <TraceContextMenu
          x={contextMenu.x}
          y={contextMenu.y}
          row={ctxRow}
          cfg={ctxCfg}
          globalRadix={radix}
          isExpanded={ctxExpanded}
          isRefClock={refClock?.signal === ctxRow.path}
          traceGroups={traceGroups}
          onClose={() => setContextMenu(null)}
          onSetSignalConfig={onSetSignalConfig}
          onToggleExpandBus={onToggleExpandBus}
          onSetRefClock={(sig) =>
            setRefClock(
              sig ? { signal: sig, edge: "posedge", showEdgeArrows: true, showCycleRuler: true } : null,
            )
          }
          onRunCone={onRunCone}
          onTraceLoads={(p) => void runTraceLoads(p)}
          onRunXOrigin={onRunXOrigin}
          onWhyValue={(p) => void whySignalValue(p)}
          onOpenForce={onOpenForce}
          onGoToSource={(p) => void goToSignalSource(p)}
          onAssignSignalGroup={onAssignSignalGroup}
          onCreateGroup={onCreateGroup}
          onRemoveSignal={onRemoveSignal}
        />
      )}

      {/* Horizontal Timeline Scrollbar (aligned with waveform canvas) */}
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
            onClick={() => panWindowByDelta(-Math.max(step, visibleSpan * 0.25))}
            title="Scroll timeline left"
          >
            ◀
          </button>
          <div
            ref={hScrollTrackRef}
            className={`wave-hscroll-track ${isZoomedIn ? "zoomed" : "full"}`}
            data-testid="wave-hscroll-track"
            role="scrollbar"
            aria-orientation="horizontal"
            aria-valuemin={0}
            aria-valuemax={endMax}
            aria-valuenow={tStart}
            onMouseDown={onHScrollTrackMouseDown}
          >
            <div
              className="wave-hscroll-thumb"
              data-testid="wave-hscroll-thumb"
              style={{
                left: `${hThumbLeftPct}%`,
                width: `${hThumbWidthPct}%`,
              }}
              onMouseDown={onHScrollThumbMouseDown}
              title={`Viewport [${formatTimeWithUnit(tStart, timescale)} .. ${formatTimeWithUnit(tEnd, timescale)}] of ${formatTimeWithUnit(endMax, timescale)}`}
            />
          </div>
          <button
            type="button"
            className="wave-hscroll-btn"
            data-testid="wave-hscroll-right"
            aria-label="Pan waveform right"
            disabled={!isZoomedIn || tEnd >= endMax}
            onClick={() => panWindowByDelta(Math.max(step, visibleSpan * 0.25))}
            title="Scroll timeline right"
          >
            ▶
          </button>
        </div>
      </div>

      {/* Compact Single-Line Footer */}
      <div className="trace-footer small muted mono">
        <span className="trace-footer-window">
          [{formatTimeWithUnit(tStart, timescale)}, {formatTimeWithUnit(tEnd, timescale)}] /{" "}
          {formatTimeWithUnit(endMax, timescale)}
        </span>
        <span className="trace-footer-hints">
          Drag → zoom · Drag ← full · Click: C1 · Shift+Click: C2 · M: marker · Tab: edge · Right-click: trace menu
        </span>
      </div>
    </div>
  );
}
