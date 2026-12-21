// Pure display-row layout builder for `svWave`: flattens nested signal groups,
// recursive member counts, expanded multi-bit bus rows, and cumulative Y offsets.

import type { SignalTraceRow, TraceGroup, TraceSignalConfig } from "../types";
import {
  RULER_H,
  rowHeightForDisplayKind,
  type DisplayRow,
} from "./canvasRenderer";
import { synthesizeBitRow } from "./formatters";

/**
 * Flattens nested signal groups, expanded multi-bit bus rows, and ungrouped
 * traces into a pixel-positioned {@link DisplayRow} array and total canvas height.
 */
export function buildTraceDisplayRows(
  rows: readonly SignalTraceRow[],
  traceGroups: readonly TraceGroup[],
  traceSignalConfigs: Record<string, TraceSignalConfig>,
  expandedSet: ReadonlySet<string>,
): { displayRows: DisplayRow[]; totalH: number } {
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
}
