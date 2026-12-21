/**
 * Keyboard navigation and shortcut controller hook for `svWave` (`TraceView`).
 *
 * Handles row focus traversal (`ArrowUp`/`ArrowDown`/`Home`/`End`/`PageUp`/`PageDown`),
 * timeline pan and C1 stepping (`ArrowLeft`/`ArrowRight` + `Shift`), group/bus expansion,
 * signal reordering (`Alt+Arrow`), search focus (`Cmd/Ctrl+F`), marker placement (`M`),
 * relation arrow mode (`A`/`Escape`), zoom history (`[`/`]`), transition stepping (`Tab`/`N`),
 * driver/load tracing (`Ctrl+D`/`L`), removal (`Delete`/`Backspace`), and color presets (`0`–`6`).
 */

import { useEffect, type Dispatch, type RefObject, type SetStateAction } from "react";
import type { SignalTraceRow, TraceGroup, TraceSignalConfig } from "../types";
import { RULER_H, type DisplayRow } from "./canvasRenderer";
import { TRACE_COLOR_PRESETS } from "./formatters";
import { snapToTimescale } from "./timescale";
import { isTypingElement } from "./waveDnd";
import { findAdjacentTransition } from "./waveSearch";

/** Context menu position and target signal path. */
export interface TraceContextMenuTarget {
  x: number;
  y: number;
  path: string;
}

/** Parameters consumed by {@link useTraceKeyboard}. */
export interface UseTraceKeyboardOptions {
  rootRef: RefObject<HTMLDivElement | null>;
  traceGridRef: RefObject<HTMLDivElement | null>;
  rows: readonly SignalTraceRow[];
  displayRows: readonly DisplayRow[];
  traceGroups: readonly TraceGroup[];
  traceSignalConfigs: Record<string, TraceSignalConfig>;
  selectedSignal: string | null;
  focusedGroupId: string | null;
  focusedBitKey: string | null;
  viewportH: number;
  tStart: number;
  tEnd: number;
  step: number;
  endMax: number;
  c1: number | null;
  c2: number | null;
  arrowMode: boolean;
  pendingArrowAnchor: { signal: string; time: number } | null;
  setScrollTop: Dispatch<SetStateAction<number>>;
  setFocusedGroupId: Dispatch<SetStateAction<string | null>>;
  setFocusedBitKey: Dispatch<SetStateAction<string | null>>;
  setAddingGroup: Dispatch<SetStateAction<boolean>>;
  setNewGroupDraft: Dispatch<SetStateAction<string>>;
  setAddingSubgroupParentId: Dispatch<SetStateAction<string | null>>;
  setNewSubgroupDraft: Dispatch<SetStateAction<string>>;
  setContextMenu: Dispatch<SetStateAction<TraceContextMenuTarget | null>>;
  setArrowMode: Dispatch<SetStateAction<boolean>>;
  setPendingArrowAnchor: Dispatch<SetStateAction<{ signal: string; time: number } | null>>;
  handleDropMarkerAt: (rawTime: number) => void;
  centerCursorAt: (targetTime: number) => void;
  zoomBack: () => Promise<void>;
  zoomForward: () => Promise<void>;
  onFocusTime: (tStart: number, tEnd: number, c1: number | null, c2: number | null) => void;
  onSelectSignal: (path: string) => void;
  onReorderSignal?: (path: string, delta: -1 | 1) => void;
  onToggleExpandBus?: (path: string) => void;
  onToggleGroup?: (groupId: string) => void;
  onCreateGroup?: (name: string, initialSignal?: string, parentId?: string | null) => string;
  onRunCone: (path: string) => void;
  runTraceLoads: (signal: string) => Promise<unknown>;
  onRemoveSignal: (path: string) => void;
  onSetSignalConfig?: (path: string, partial: Partial<TraceSignalConfig>) => void;
}

/**
 * Registers global `keydown` shortcuts scoped to the `svWave` waveform viewer.
 *
 * @param opts - Waveform state, refs, and callbacks bound to the keyboard handler.
 */
export function useTraceKeyboard(opts: UseTraceKeyboardOptions): void {
  const {
    rootRef,
    traceGridRef,
    rows,
    displayRows,
    traceGroups,
    traceSignalConfigs,
    selectedSignal,
    focusedGroupId,
    focusedBitKey,
    viewportH,
    tStart,
    tEnd,
    step,
    endMax,
    c1,
    c2,
    arrowMode,
    pendingArrowAnchor,
    setScrollTop,
    setFocusedGroupId,
    setFocusedBitKey,
    setAddingGroup,
    setNewGroupDraft,
    setAddingSubgroupParentId,
    setNewSubgroupDraft,
    setContextMenu,
    setArrowMode,
    setPendingArrowAnchor,
    handleDropMarkerAt,
    centerCursorAt,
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
    onRemoveSignal,
    onSetSignalConfig,
  } = opts;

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

      // ↑ / ↓ / Home / End / PageUp / PageDown -> navigate visible waveform rows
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

      // ← / → -> collapse/expand focused group, Shift+←/→ step C1 by 1 tick, or pan timeline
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
      // Number keys 1–6 (and 0 for Default) recolor the selected signal on the fly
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
    rootRef,
    traceGridRef,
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
    setScrollTop,
    setFocusedGroupId,
    setFocusedBitKey,
    setAddingGroup,
    setNewGroupDraft,
    setAddingSubgroupParentId,
    setNewSubgroupDraft,
    setContextMenu,
    setArrowMode,
    setPendingArrowAnchor,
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
}
