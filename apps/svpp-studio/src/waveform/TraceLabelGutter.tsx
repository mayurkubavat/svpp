/**
 * Watched signal, group, and expanded-bit label gutter for `svWave` (`TraceView`).
 *
 * Renders the left-hand signal list aligned pixel-for-pixel with the Canvas2D
 * waveform rows, supporting inline group creation/renaming, subgroup nesting,
 * bus bit expansion, Drag-and-Drop reordering/grouping, and context menus.
 */

import type { Dispatch, SetStateAction } from "react";
import type { Radix } from "../types";
import type { DisplayRow } from "./canvasRenderer";
import { colorHexForPreset, formatC1Value } from "./formatters";
import { formatTimeWithUnit, type TimescaleMeta } from "./timescale";
import {
  DND_REORDER_MIME,
  DND_WAVE_TRACE_MIME,
  extractDroppedSignals,
  extractReorderPath,
  hasAllowedWaveDndMime,
} from "./waveDnd";

/** Props for {@link TraceLabelGutter}. */
export interface TraceLabelGutterProps {
  displayRows: readonly DisplayRow[];
  totalH: number;
  radix: Radix;
  c2: number | null;
  timescale: TimescaleMeta;
  selectedSignal: string | null;
  focusedGroupId: string | null;
  dragOverRowPath: string | null;
  addingGroup: boolean;
  newGroupDraft: string;
  renamingGroupId: string | null;
  renameDraft: string;
  addingSubgroupParentId: string | null;
  newSubgroupDraft: string;
  setDropActive: Dispatch<SetStateAction<boolean>>;
  setDragOverRowPath: Dispatch<SetStateAction<string | null>>;
  setAddingGroup: Dispatch<SetStateAction<boolean>>;
  setNewGroupDraft: Dispatch<SetStateAction<string>>;
  setRenamingGroupId: Dispatch<SetStateAction<string | null>>;
  setRenameDraft: Dispatch<SetStateAction<string>>;
  setAddingSubgroupParentId: Dispatch<SetStateAction<string | null>>;
  setNewSubgroupDraft: Dispatch<SetStateAction<string>>;
  onSelectSignal: (path: string) => void;
  onRunCone: (path: string) => void;
  onOpenContextMenu: (e: React.MouseEvent, path: string) => void;
  onMoveSignalTo?: (fromPath: string, toPath: string) => void;
  onAddSignals?: (paths: string[]) => void;
  onToggleExpandBus?: (path: string) => void;
  onCreateGroup?: (name: string, initialSignal?: string, parentId?: string | null) => string;
  onRenameGroup?: (groupId: string, name: string) => void;
  onToggleGroup?: (groupId: string) => void;
  onDeleteGroup?: (groupId: string) => void;
  onAssignSignalGroup?: (path: string, groupId: string | null) => void;
}

/**
 * Renders the scrollable signal/group/bit gutter aligned with the `svWave` canvas.
 */
export function TraceLabelGutter({
  displayRows,
  totalH,
  radix,
  c2,
  timescale,
  selectedSignal,
  focusedGroupId,
  dragOverRowPath,
  addingGroup,
  newGroupDraft,
  renamingGroupId,
  renameDraft,
  addingSubgroupParentId,
  newSubgroupDraft,
  setDropActive,
  setDragOverRowPath,
  setAddingGroup,
  setNewGroupDraft,
  setRenamingGroupId,
  setRenameDraft,
  setAddingSubgroupParentId,
  setNewSubgroupDraft,
  onSelectSignal,
  onRunCone,
  onOpenContextMenu,
  onMoveSignalTo,
  onAddSignals,
  onToggleExpandBus,
  onCreateGroup,
  onRenameGroup,
  onToggleGroup,
  onDeleteGroup,
  onAssignSignalGroup,
}: TraceLabelGutterProps) {
  return (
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
        {c2 !== null && (
          <span
            className="trace-head-c2 mono"
            title={`Secondary cursor C2=${formatTimeWithUnit(c2, timescale)}`}
          >
            Δ
          </span>
        )}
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
                  borderLeft: `3px solid ${grpHex ?? "var(--wave-group-accent, var(--st-z))"}`,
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
              onDoubleClick={() => {
                onSelectSignal(row.path);
                onRunCone(row.path);
              }}
              onContextMenu={(e) => onOpenContextMenu(e, row.path)}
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
                title={`${row.path} (double-click to trace drivers; right-click for menu)`}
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
  );
}
