// svTree split Design Explorer:
// - Top pane (`design-hierarchy-tree`): collapsible nested SV scope/instance tree
//   with monochrome 14px SVG scope icons, kind badge, signal count, and keyboard arrow navigation.
// - Bottom pane (`design-signals-table`): clean 3-column signals table
//   (`Signal Name | Kind/Width | Value @ C1`) with instant filter, Cmd/Ctrl & Shift multi-select,
//   double-click add, HTML5 DnD (`application/x-svpp-signal` + `application/x-svpp-signals`),
//   keyboard shortcuts (`Enter` add to wave, `Ctrl+D` trace driver cone), and ZERO inline row buttons.
// - Right-click Portal context menu (`explorer-signal-context-menu`) rendered at `z-index: 10000`.

import { useEffect, useMemo, useRef, useState } from "react";
import { useWindowDrag } from "../hooks/useWindowDrag";
import {
  ChevronDownIcon,
  ChevronRightIcon,
  ScopeGenerateIcon,
  ScopeInstanceIcon,
  ScopeInterfaceIcon,
  ScopeModuleIcon,
  ScopePackageIcon,
} from "./Icons";
import { PortalMenu } from "./PortalMenu";
import type { ScopeNode, SignalSummary } from "../types";
import { DND_SIGNAL_MIME, DND_SIGNALS_MIME } from "../waveform/waveDnd";

export { DND_SIGNAL_MIME, DND_SIGNALS_MIME };

/** Structural kind inferred for a SystemVerilog hierarchy scope segment. */
export type HierarchyScopeKind = "module" | "instance" | "interface" | "generate" | "package";

/** Tree node representing a SystemVerilog scope and its direct/recursive signals. */
export interface HierarchyTreeNode {
  fullPath: string;
  label: string;
  parentPath: string | null;
  depth: number;
  kind: HierarchyScopeKind;
  directSignals: SignalSummary[];
  subtreeSignals: SignalSummary[];
  totalSignalCount: number;
  children: HierarchyTreeNode[];
}

/**
 * Infers the SystemVerilog scope kind (module, instance, interface, generate,
 * or package) from a hierarchy path segment and nesting depth.
 *
 * @param segment - Leaf scope segment name.
 * @param depth - Zero-based nesting depth in the hierarchy tree.
 * @returns Inferred {@link HierarchyScopeKind}.
 */
export function inferScopeKind(segment: string, depth: number): HierarchyScopeKind {
  const low = segment.toLowerCase();
  if (segment.includes("::") || low.endsWith("_pkg") || low.startsWith("pkg_") || low === "pkg") {
    return "package";
  }
  if (segment.includes("[") || low.startsWith("gen_") || low.startsWith("g_") || low === "gen") {
    return "generate";
  }
  if (
    low.endsWith("_if") ||
    low.endsWith("_intf") ||
    low.startsWith("if_") ||
    low === "intf" ||
    low.includes("interface")
  ) {
    return "interface";
  }
  return depth === 0 ? "module" : "instance";
}

/**
 * Returns the compact display badge text for a {@link HierarchyScopeKind}.
 *
 * @param kind - Scope kind to format.
 * @returns Short monospace label (`"mod"`, `"inst"`, `"if"`, `"gen"`, or `"pkg"`).
 */
export function scopeKindBadge(kind: HierarchyScopeKind): string {
  switch (kind) {
    case "module":
      return "mod";
    case "instance":
      return "inst";
    case "interface":
      return "if";
    case "generate":
      return "gen";
    case "package":
      return "pkg";
  }
}

/**
 * Builds a nested hierarchy tree from flat dot-delimited {@link ScopeNode} records,
 * computing deduplicated recursive signal lists and counts per node.
 *
 * @param scopes - Flat list of elaborated scopes from the workspace summary.
 * @returns Top-level hierarchy tree roots.
 */
export function buildHierarchyTree(scopes: ScopeNode[]): HierarchyTreeNode[] {
  const nodeMap = new Map<string, HierarchyTreeNode>();
  const roots: HierarchyTreeNode[] = [];

  const ensureNode = (fullPath: string, label: string, parentPath: string | null, depth: number) => {
    const existing = nodeMap.get(fullPath);
    if (existing) return existing;
    const node: HierarchyTreeNode = {
      fullPath,
      label,
      parentPath,
      depth,
      kind: inferScopeKind(label, depth),
      directSignals: [],
      subtreeSignals: [],
      totalSignalCount: 0,
      children: [],
    };
    nodeMap.set(fullPath, node);
    if (parentPath === null) {
      roots.push(node);
    } else {
      const parent = nodeMap.get(parentPath);
      if (parent && !parent.children.some((c) => c.fullPath === fullPath)) {
        parent.children.push(node);
      }
    }
    return node;
  };

  for (const sc of scopes) {
    const raw = (sc.scope || "top").trim();
    const parts = raw.split(".").filter(Boolean);
    const segments = parts.length > 0 ? parts : ["top"];
    let acc = "";
    let parent: string | null = null;
    for (let i = 0; i < segments.length; i++) {
      const seg = segments[i];
      acc = acc ? `${acc}.${seg}` : seg;
      const node = ensureNode(acc, seg, parent, i);
      if (i === segments.length - 1) {
        node.directSignals = [...node.directSignals, ...sc.signals];
      }
      parent = acc;
    }
  }

  const computeSubtree = (node: HierarchyTreeNode): SignalSummary[] => {
    const seen = new Set<string>();
    const combined: SignalSummary[] = [];
    for (const s of node.directSignals) {
      if (!seen.has(s.path)) {
        seen.add(s.path);
        combined.push(s);
      }
    }
    for (const child of node.children) {
      for (const s of computeSubtree(child)) {
        if (!seen.has(s.path)) {
          seen.add(s.path);
          combined.push(s);
        }
      }
    }
    node.subtreeSignals = combined;
    node.totalSignalCount = combined.length;
    return combined;
  };

  for (const root of roots) {
    computeSubtree(root);
  }
  return roots;
}

function flattenVisibleTree(
  nodes: HierarchyTreeNode[],
  collapsed: Record<string, boolean>,
): HierarchyTreeNode[] {
  const out: HierarchyTreeNode[] = [];
  const walk = (list: HierarchyTreeNode[]) => {
    for (const n of list) {
      out.push(n);
      if (n.children.length > 0 && !collapsed[n.fullPath]) {
        walk(n.children);
      }
    }
  };
  walk(nodes);
  return out;
}

function ScopeIcon({ kind }: { kind: HierarchyScopeKind }) {
  switch (kind) {
    case "module":
      return <ScopeModuleIcon size={14} className="hier-icon" />;
    case "interface":
      return <ScopeInterfaceIcon size={14} className="hier-icon" />;
    case "generate":
      return <ScopeGenerateIcon size={14} className="hier-icon" />;
    case "package":
      return <ScopePackageIcon size={14} className="hier-icon" />;
    case "instance":
    default:
      return <ScopeInstanceIcon size={14} className="hier-icon" />;
  }
}

function formatKindWidth(sig: SignalSummary): string {
  if (sig.width <= 1) {
    return sig.signed ? "signed" : "logic";
  }
  return `${sig.signed ? "signed" : "logic"} [${sig.width - 1}:0]`;
}

function compactKindWidth(sig: SignalSummary): string {
  if (sig.width <= 1) {
    return sig.signed ? "s1b" : "1b";
  }
  return `${sig.signed ? "s" : ""}[${sig.width - 1}:0]`;
}

function compactTreeValue(sig: SignalSummary): string {
  const v = sig.value_at_c1.trim();
  if (sig.width <= 1) return v;
  const binMatch = v.match(/^(\d+)'[bB]([01xXzZ_]+)$/);
  if (binMatch) {
    const bits = binMatch[2].replace(/_/g, "").toLowerCase();
    if (bits.length > 0 && bits.split("").every((c) => c === "x")) return `${sig.width}'hx`;
    if (bits.length > 0 && bits.split("").every((c) => c === "z")) return `${sig.width}'hz`;
  }
  const hexMatch = v.match(/^(\d+)'[hH]([0-9a-fA-FxXzZ_]+)$/);
  if (hexMatch) {
    const digits = hexMatch[2].replace(/_/g, "").toLowerCase();
    if (digits.length > 0 && digits.split("").every((c) => c === "x")) return `${sig.width}'hx`;
    if (digits.length > 0 && digits.split("").every((c) => c === "z")) return `${sig.width}'hz`;
  }
  return v;
}

function valueClass(sig: SignalSummary): string {
  if (sig.has_x) return "val-x";
  if (sig.has_z) return "val-z";
  if (sig.value_at_c1.endsWith("'b1") || sig.value_at_c1 === "1") return "val-one";
  return "val-zero";
}

function attachDragPayload(e: React.DragEvent, paths: string[]) {
  const payload = JSON.stringify(paths);
  try {
    e.dataTransfer.setData(DND_SIGNAL_MIME, payload);
    e.dataTransfer.setData(DND_SIGNALS_MIME, payload);
    e.dataTransfer.setData("text/plain", paths.join("\n"));
    e.dataTransfer.effectAllowed = "copy";
  } catch {
    // jsdom / constrained drag environments may omit setData
  }
}

function copyTextFallback(text: string) {
  try {
    if (navigator.clipboard && typeof navigator.clipboard.writeText === "function") {
      void navigator.clipboard.writeText(text);
      return;
    }
  } catch {
    // fallback below
  }
  try {
    const ta = document.createElement("textarea");
    ta.value = text;
    ta.style.position = "fixed";
    ta.style.opacity = "0";
    document.body.appendChild(ta);
    ta.select();
    document.execCommand("copy");
    document.body.removeChild(ta);
  } catch {
    // noop in environments without clipboard
  }
}

/** Props for {@link DesignTree}. */
export interface DesignTreeProps {
  scopes: ScopeNode[];
  selectedSignal: string | null;
  c1: number | null;
  simAvailable?: boolean;
  onSelectSignal: (path: string) => void;
  onToggleWatch: (path: string) => void;
  onAddSignals?: (paths: string[]) => void;
  onRunCone: (path: string) => void;
  onRunXOrigin: (path: string) => void;
  onWhyValue?: (path: string) => void;
  onOpenWhatIf?: (path: string) => void;
  onOpenForce?: (path: string) => void;
  onGoToSource?: (path: string) => void;
  onCopyPath?: (path: string) => void;
}

/**
 * Split svTree Design Explorer rendering a collapsible hierarchy tree above
 * a filterable multi-select signals table with Drag-and-Drop and context menus.
 */
export function DesignTree({
  scopes,
  selectedSignal,
  c1,
  simAvailable,
  onSelectSignal,
  onToggleWatch,
  onAddSignals,
  onRunCone,
  onRunXOrigin,
  onWhyValue,
  onOpenWhatIf,
  onOpenForce,
  onGoToSource,
  onCopyPath,
}: DesignTreeProps) {
  const [filter, setFilter] = useState("");
  const [collapsed, setCollapsed] = useState<Record<string, boolean>>({});
  const [selectedScope, setSelectedScope] = useState<string | null>(null);
  const [selectedPaths, setSelectedPaths] = useState<string[]>([]);
  const [anchorPath, setAnchorPath] = useState<string | null>(null);
  const [splitPct, setSplitPct] = useState(38);
  const [sigContextMenu, setSigContextMenu] = useState<{
    x: number;
    y: number;
    sig: SignalSummary;
  } | null>(null);
  const [scopeContextMenu, setScopeContextMenu] = useState<{
    x: number;
    y: number;
    node: HierarchyTreeNode;
  } | null>(null);

  const rootRef = useRef<HTMLDivElement | null>(null);
  const filterInputRef = useRef<HTMLInputElement | null>(null);
  const signalsListRef = useRef<HTMLDivElement | null>(null);
  const { startDrag } = useWindowDrag();

  const treeRoots = useMemo(() => buildHierarchyTree(scopes), [scopes]);
  const visibleNodes = useMemo(
    () => flattenVisibleTree(treeRoots, collapsed),
    [treeRoots, collapsed],
  );
  const nodeByPath = useMemo(() => {
    const m = new Map<string, HierarchyTreeNode>();
    const walk = (list: HierarchyTreeNode[]) => {
      for (const n of list) {
        m.set(n.fullPath, n);
        walk(n.children);
      }
    };
    walk(treeRoots);
    return m;
  }, [treeRoots]);

  const allSignals = useMemo(() => scopes.flatMap((sc) => sc.signals), [scopes]);

  // Keep selectedScope valid when design/demo changes.
  useEffect(() => {
    if (selectedScope && nodeByPath.has(selectedScope)) return;
    const firstWithSignals = visibleNodes.find((n) => n.directSignals.length > 0) ?? visibleNodes[0];
    setSelectedScope(firstWithSignals ? firstWithSignals.fullPath : null);
  }, [nodeByPath, visibleNodes, selectedScope]);

  // Sync external selectedSignal into selection set if nothing selected locally.
  useEffect(() => {
    if (!selectedSignal) return;
    setSelectedPaths((prev) => (prev.includes(selectedSignal) ? prev : [selectedSignal]));
  }, [selectedSignal]);

  const activeScopeNode = selectedScope ? (nodeByPath.get(selectedScope) ?? null) : null;

  const baseSignals = useMemo(() => {
    if (!activeScopeNode) return allSignals;
    if (activeScopeNode.directSignals.length > 0) return activeScopeNode.directSignals;
    return activeScopeNode.subtreeSignals;
  }, [activeScopeNode, allSignals]);

  const filteredSignals = useMemo(() => {
    const q = filter.trim().toLowerCase();
    if (!q) return baseSignals;
    const inScope = baseSignals.filter(
      (s) =>
        s.name.toLowerCase().includes(q) ||
        s.path.toLowerCase().includes(q) ||
        s.value_at_c1.toLowerCase().includes(q) ||
        formatKindWidth(s).toLowerCase().includes(q),
    );
    if (inScope.length > 0 || !activeScopeNode) return inScope;
    // Fallback to global search when active scope has 0 matches so quick search always finds signals.
    return allSignals.filter(
      (s) =>
        s.name.toLowerCase().includes(q) ||
        s.path.toLowerCase().includes(q) ||
        s.value_at_c1.toLowerCase().includes(q) ||
        formatKindWidth(s).toLowerCase().includes(q),
    );
  }, [baseSignals, allSignals, activeScopeNode, filter]);

  const addSignalPaths = (paths: string[]) => {
    if (paths.length === 0) return;
    if (onAddSignals) {
      onAddSignals(paths);
    } else {
      for (const p of paths) onToggleWatch(p);
    }
  };

  const toggleCollapse = (fullPath: string) => {
    setCollapsed((prev) => ({ ...prev, [fullPath]: !prev[fullPath] }));
  };

  const handleTreeKeyDown = (e: React.KeyboardEvent<HTMLDivElement>) => {
    if (visibleNodes.length === 0) return;
    const curIdx = selectedScope
      ? visibleNodes.findIndex((n) => n.fullPath === selectedScope)
      : 0;
    const idx = curIdx >= 0 ? curIdx : 0;
    const cur = visibleNodes[idx];

    if (e.key === "ArrowDown") {
      e.preventDefault();
      const next = visibleNodes[Math.min(visibleNodes.length - 1, idx + 1)];
      if (next) setSelectedScope(next.fullPath);
    } else if (e.key === "ArrowUp") {
      e.preventDefault();
      const prev = visibleNodes[Math.max(0, idx - 1)];
      if (prev) setSelectedScope(prev.fullPath);
    } else if (e.key === "ArrowRight") {
      e.preventDefault();
      if (cur.children.length > 0) {
        if (collapsed[cur.fullPath]) {
          toggleCollapse(cur.fullPath);
        } else {
          setSelectedScope(cur.children[0].fullPath);
        }
      }
    } else if (e.key === "ArrowLeft") {
      e.preventDefault();
      if (cur.children.length > 0 && !collapsed[cur.fullPath]) {
        toggleCollapse(cur.fullPath);
      } else if (cur.parentPath) {
        setSelectedScope(cur.parentPath);
      }
    } else if (e.key === "Enter" || e.key === " ") {
      e.preventDefault();
      setSelectedScope(cur.fullPath);
    }
  };

  const handleSignalClick = (sig: SignalSummary, e: React.MouseEvent) => {
    const isMeta = e.metaKey || e.ctrlKey;
    if (e.shiftKey && anchorPath) {
      const aIdx = filteredSignals.findIndex((s) => s.path === anchorPath);
      const bIdx = filteredSignals.findIndex((s) => s.path === sig.path);
      if (aIdx >= 0 && bIdx >= 0) {
        const [lo, hi] = aIdx <= bIdx ? [aIdx, bIdx] : [bIdx, aIdx];
        const range = filteredSignals.slice(lo, hi + 1).map((s) => s.path);
        setSelectedPaths(range);
        onSelectSignal(sig.path);
        return;
      }
    }
    if (isMeta) {
      setSelectedPaths((prev) =>
        prev.includes(sig.path) ? prev.filter((p) => p !== sig.path) : [...prev, sig.path],
      );
      setAnchorPath(sig.path);
      onSelectSignal(sig.path);
      return;
    }
    setSelectedPaths([sig.path]);
    setAnchorPath(sig.path);
    onSelectSignal(sig.path);
  };

  const handleSignalsKeyDown = (e: React.KeyboardEvent<HTMLDivElement>) => {
    if (filteredSignals.length === 0) return;
    const activePath = selectedSignal ?? selectedPaths[selectedPaths.length - 1] ?? null;
    const curIdx = activePath ? filteredSignals.findIndex((s) => s.path === activePath) : -1;
    const activeSig = curIdx >= 0 ? filteredSignals[curIdx] : filteredSignals[0];

    if (e.key === "ArrowDown" || e.key === "ArrowUp") {
      e.preventDefault();
      const nextIdx =
        e.key === "ArrowDown"
          ? Math.min(filteredSignals.length - 1, curIdx + 1)
          : Math.max(0, curIdx <= 0 ? 0 : curIdx - 1);
      const target = filteredSignals[nextIdx];
      if (!target) return;
      if (e.shiftKey && anchorPath) {
        const aIdx = filteredSignals.findIndex((s) => s.path === anchorPath);
        if (aIdx >= 0) {
          const [lo, hi] = aIdx <= nextIdx ? [aIdx, nextIdx] : [nextIdx, aIdx];
          setSelectedPaths(filteredSignals.slice(lo, hi + 1).map((s) => s.path));
        } else {
          setSelectedPaths([target.path]);
          setAnchorPath(target.path);
        }
      } else {
        setSelectedPaths([target.path]);
        setAnchorPath(target.path);
      }
      onSelectSignal(target.path);
      return;
    }

    if (e.key === "Enter" && activeSig) {
      e.preventDefault();
      const toAdd =
        selectedPaths.length > 0 && selectedPaths.includes(activeSig.path)
          ? selectedPaths
          : [activeSig.path];
      addSignalPaths(toAdd);
      return;
    }

    if ((e.ctrlKey || e.metaKey) && e.key.toLowerCase() === "d" && activeSig) {
      e.preventDefault();
      e.stopPropagation();
      onRunCone(activeSig.path);
    }
  };

  const startSplitResize = (e: React.MouseEvent) => {
    e.preventDefault();
    const container = rootRef.current;
    if (!container) return;
    const rect = container.getBoundingClientRect();
    if (rect.height <= 0) return;

    startDrag({
      onMove: (ev) => {
        const pct = ((ev.clientY - rect.top) / rect.height) * 100;
        setSplitPct(Math.max(20, Math.min(72, Math.round(pct))));
      },
    });
  };

  const multipleScopes = nodeByPath.size > 1;
  const ctxPaths =
    sigContextMenu && selectedPaths.includes(sigContextMenu.sig.path) && selectedPaths.length > 1
      ? selectedPaths
      : sigContextMenu
        ? [sigContextMenu.sig.path]
        : [];

  return (
    <div
      ref={rootRef}
      className="pane-column explorer-split"
      data-testid="design-tree"
      onKeyDown={(e) => {
        const tag = (e.target as HTMLElement | null)?.tagName;
        const isInput = tag === "INPUT" || tag === "TEXTAREA" || tag === "SELECT";
        if (isInput) return;
        const mod = e.metaKey || e.ctrlKey;
        if ((!mod && !e.altKey && e.key === "/") || (mod && !e.altKey && e.key.toLowerCase() === "f")) {
          e.preventDefault();
          e.stopPropagation();
          filterInputRef.current?.focus();
          filterInputRef.current?.select();
        }
      }}
    >
      {/* Top Pane: svTree Collapsible Design Hierarchy Tree */}
      <section
        className="explorer-hier-pane"
        style={{ flexBasis: `${splitPct}%` }}
        aria-label="Design hierarchy pane"
      >
        <div className="explorer-section-bar">
          <span className="explorer-section-title strong small">Hierarchy</span>
          <span className="muted small mono">{nodeByPath.size}</span>
          {multipleScopes && (
            <button
              type="button"
              className={`explorer-scope-pill mono ${selectedScope === null ? "on" : ""}`}
              data-testid="explorer-all-scopes-btn"
              title="Show signals from all scopes"
              onClick={() => setSelectedScope(null)}
            >
              All
            </button>
          )}
        </div>

        <div
          className="explorer-hier-scroll"
          role="tree"
          aria-label="Design hierarchy"
          data-testid="design-hierarchy-tree"
          tabIndex={0}
          onKeyDown={handleTreeKeyDown}
        >
          {visibleNodes.length === 0 ? (
            <p className="empty small">No design scopes loaded.</p>
          ) : (
            visibleNodes.map((node) => {
              const hasChildren = node.children.length > 0;
              const isClosed = !!collapsed[node.fullPath];
              const isSelected = selectedScope === node.fullPath;
              const dragPaths =
                node.directSignals.length > 0
                  ? node.directSignals.map((s) => s.path)
                  : node.subtreeSignals.map((s) => s.path);

              return (
                <div
                  key={node.fullPath}
                  role="treeitem"
                  aria-expanded={hasChildren ? !isClosed : undefined}
                  aria-selected={isSelected}
                  data-testid={`tree-scope-${node.fullPath}`}
                  data-scope-kind={node.kind}
                  data-depth={node.depth}
                  draggable
                  className={`hier-row ${isSelected ? "selected" : ""}`}
                  style={{ paddingLeft: `${8 + node.depth * 14}px` }}
                  title={`${node.fullPath} (${node.kind}, ${node.totalSignalCount} signals) — drag to add to Waveform`}
                  onDragStart={(e) => attachDragPayload(e, dragPaths)}
                  onClick={() => setSelectedScope(node.fullPath)}
                  onDoubleClick={() => {
                    if (hasChildren) {
                      toggleCollapse(node.fullPath);
                    } else {
                      addSignalPaths(dragPaths);
                    }
                  }}
                  onContextMenu={(e) => {
                    e.preventDefault();
                    setSelectedScope(node.fullPath);
                    setSigContextMenu(null);
                    setScopeContextMenu({ x: e.clientX, y: e.clientY, node });
                  }}
                >
                  {hasChildren ? (
                    <span
                      className="hier-chevron"
                      data-testid={`tree-scope-toggle-${node.fullPath}`}
                      aria-hidden="true"
                      onClick={(e) => {
                        e.stopPropagation();
                        toggleCollapse(node.fullPath);
                      }}
                    >
                      {isClosed ? <ChevronRightIcon size={12} /> : <ChevronDownIcon size={12} />}
                    </span>
                  ) : (
                    <span className="hier-chevron-spacer" aria-hidden="true" />
                  )}

                  <ScopeIcon kind={node.kind} />
                  <span className="hier-label mono ellipsis">{node.label}</span>
                  <span className={`hier-kind-badge mono kind-${node.kind}`}>
                    {scopeKindBadge(node.kind)}
                  </span>
                  <span className="hier-count muted mono">{node.totalSignalCount}</span>
                </div>
              );
            })
          )}
        </div>
      </section>

      {/* Draggable horizontal split divider */}
      <div
        className="explorer-splitter"
        role="separator"
        aria-orientation="horizontal"
        aria-label="Resize hierarchy and signals panes"
        onMouseDown={startSplitResize}
      />

      {/* Bottom Pane: Clean svTree Signals Table (ZERO inline row buttons) */}
      <section
        className="explorer-signals-pane"
        data-testid="design-signals-table"
        aria-label="Design signals table"
      >
        <div className="explorer-scope-crumb" title={activeScopeNode ? activeScopeNode.fullPath : "All scopes"}>
          <span className="explorer-crumb-path mono ellipsis">
            {activeScopeNode ? activeScopeNode.fullPath.split(".").join(" › ") : "All scopes"}
          </span>
          <span className="explorer-sig-count mono" title="Visible / total signals">
            {filteredSignals.length === allSignals.length
              ? `${allSignals.length} sigs`
              : `${filteredSignals.length}/${allSignals.length}`}
          </span>
        </div>

        <div className="pane-bar explorer-filter-bar">
          <input
            ref={filterInputRef}
            className="pane-filter mono small"
            data-testid="explorer-signal-filter"
            type="search"
            placeholder={activeScopeNode ? `Filter ${activeScopeNode.label}…` : "Filter signals…"}
            aria-label="Filter signals or scopes"
            value={filter}
            onChange={(e) => setFilter(e.target.value)}
            onKeyDown={(e) => {
              if (e.key === "Escape") {
                e.preventDefault();
                e.stopPropagation();
                if (filter) setFilter("");
                signalsListRef.current?.focus();
              } else if (e.key === "ArrowDown") {
                e.preventDefault();
                signalsListRef.current?.focus();
              }
            }}
          />
        </div>

        <div className="signals-table-head mono" role="row">
          <span className="sig-col-name">Signal</span>
          <span className="sig-col-kind">Width</span>
          <span className="sig-col-val">@ C1</span>
        </div>

        <div
          ref={signalsListRef}
          className="signals-table-body"
          role="listbox"
          aria-label="Scope signals"
          aria-multiselectable="true"
          tabIndex={0}
          onKeyDown={handleSignalsKeyDown}
        >
          {filteredSignals.length === 0 ? (
            <p className="empty small">No matching signals.</p>
          ) : (
            filteredSignals.map((sig) => {
              const isSelected =
                selectedSignal === sig.path || selectedPaths.includes(sig.path);
              const dragPaths =
                selectedPaths.includes(sig.path) && selectedPaths.length > 1
                  ? selectedPaths
                  : [sig.path];
              return (
                <div
                  key={sig.path}
                  role="option"
                  aria-selected={isSelected}
                  draggable
                  data-testid={`tree-sig-${sig.path}`}
                  data-watched={sig.watched ? "true" : "false"}
                  className={`sig-row ${sig.in_cone ? "in-cone" : ""} ${isSelected ? "selected" : ""}`}
                  title={`${sig.path} (${formatKindWidth(sig)}) = ${sig.value_at_c1} @ C1=${c1 ?? "end"} — double-click or drag to Waveform, right-click for actions`}
                  onDragStart={(e) => attachDragPayload(e, dragPaths)}
                  onClick={(e) => handleSignalClick(sig, e)}
                  onDoubleClick={() => addSignalPaths(dragPaths)}
                  onContextMenu={(e) => {
                    e.preventDefault();
                    setScopeContextMenu(null);
                    if (!selectedPaths.includes(sig.path)) {
                      setSelectedPaths([sig.path]);
                      setAnchorPath(sig.path);
                    }
                    onSelectSignal(sig.path);
                    setSigContextMenu({ x: e.clientX, y: e.clientY, sig });
                  }}
                >
                  <span className="sig-col-name mono ellipsis">
                    <span
                      className={`sig-watch-dot ${sig.watched ? "watched" : ""}`}
                      aria-hidden="true"
                    />
                    <span className="sig-leaf-name ellipsis">{sig.name}</span>
                  </span>
                  <span className="sig-col-kind mono">
                    <span className="sig-width-chip" title={formatKindWidth(sig)}>
                      {compactKindWidth(sig)}
                    </span>
                  </span>
                  <span className="sig-col-val">
                    <span
                      className={`val-badge mono ${valueClass(sig)}`}
                      title={`${sig.value_at_c1} @ C1=${c1 ?? "end"}`}
                    >
                      {compactTreeValue(sig)}
                    </span>
                  </span>
                </div>
              );
            })
          )}
        </div>
        <div className="explorer-shortcut-hint ellipsis" title="Double-click to add to waveform, Ctrl+D to trace driver cone, right-click for actions">
          Dbl-click: +Wave · Ctrl+D: Cone · Right-click: Menu
        </div>
      </section>

      {/* Portal Right-Click Context Menu for Signals */}
      <PortalMenu
        open={sigContextMenu !== null}
        onClose={() => setSigContextMenu(null)}
        position={sigContextMenu ? { x: sigContextMenu.x, y: sigContextMenu.y } : null}
        role="menu"
        ariaLabel={sigContextMenu ? `Signal actions for ${sigContextMenu.sig.path}` : "Signal actions"}
        testId="explorer-signal-context-menu"
        className="menu-pop explorer-context-menu"
        minWidth={230}
      >
        {sigContextMenu && (
          <>
            <div className="ctx-menu-head mono small ellipsis" title={sigContextMenu.sig.path}>
              {ctxPaths.length > 1
                ? `${ctxPaths.length} signals selected`
                : sigContextMenu.sig.path}
            </div>
            <button
              type="button"
              role="menuitem"
              className="menu-item"
              data-testid="ctx-explorer-add-wave"
              onClick={() => {
                addSignalPaths(ctxPaths);
                setSigContextMenu(null);
              }}
            >
              <span className="menu-check" />
              <span>
                {ctxPaths.length > 1
                  ? `Add ${ctxPaths.length} Signals to Waveform`
                  : "Add to Waveform"}
              </span>
              <span className="menu-keys mono">↵</span>
            </button>
            <div className="menu-sep" role="separator" />
            <button
              type="button"
              role="menuitem"
              className="menu-item"
              data-testid="ctx-explorer-cone"
              onClick={() => {
                onRunCone(sigContextMenu.sig.path);
                setSigContextMenu(null);
              }}
            >
              <span className="menu-check" />
              <span>Trace Driver Cone</span>
              <span className="menu-keys mono">Ctrl+D</span>
            </button>
            <button
              type="button"
              role="menuitem"
              className="menu-item"
              data-testid="ctx-explorer-xorigin"
              onClick={() => {
                onRunXOrigin(sigContextMenu.sig.path);
                setSigContextMenu(null);
              }}
            >
              <span className="menu-check" />
              <span>Find X-Origin</span>
            </button>
            <button
              type="button"
              role="menuitem"
              className="menu-item"
              data-testid="ctx-explorer-why"
              onClick={() => {
                if (onWhyValue) {
                  onWhyValue(sigContextMenu.sig.path);
                } else {
                  onRunCone(sigContextMenu.sig.path);
                }
                setSigContextMenu(null);
              }}
            >
              <span className="menu-check" />
              <span>Why Value</span>
            </button>
            <button
              type="button"
              role="menuitem"
              className="menu-item"
              data-testid="ctx-explorer-force"
              disabled={!simAvailable || (!onOpenForce && !onOpenWhatIf)}
              onClick={() => {
                if (onOpenForce) {
                  onOpenForce(sigContextMenu.sig.path);
                } else {
                  onOpenWhatIf?.(sigContextMenu.sig.path);
                }
                setSigContextMenu(null);
              }}
            >
              <span className="menu-check" />
              <span>Force / Deposit / Release</span>
            </button>
            <div className="menu-sep" role="separator" />
            <button
              type="button"
              role="menuitem"
              className="menu-item"
              data-testid="ctx-explorer-source"
              onClick={() => {
                onGoToSource?.(sigContextMenu.sig.path);
                setSigContextMenu(null);
              }}
            >
              <span className="menu-check" />
              <span>Go to Source Declaration</span>
            </button>
            <button
              type="button"
              role="menuitem"
              className="menu-item"
              data-testid="ctx-explorer-copy"
              onClick={() => {
                copyTextFallback(sigContextMenu.sig.path);
                onCopyPath?.(sigContextMenu.sig.path);
                setSigContextMenu(null);
              }}
            >
              <span className="menu-check" />
              <span>Copy Hierarchical Path</span>
            </button>
          </>
        )}
      </PortalMenu>

      {/* Portal Right-Click Context Menu for Scopes */}
      <PortalMenu
        open={scopeContextMenu !== null}
        onClose={() => setScopeContextMenu(null)}
        position={scopeContextMenu ? { x: scopeContextMenu.x, y: scopeContextMenu.y } : null}
        role="menu"
        ariaLabel={
          scopeContextMenu
            ? `Scope actions for ${scopeContextMenu.node.fullPath}`
            : "Scope actions"
        }
        testId="explorer-scope-context-menu"
        className="menu-pop explorer-context-menu"
        minWidth={220}
      >
        {scopeContextMenu && (
          <>
            <div className="ctx-menu-head mono small ellipsis" title={scopeContextMenu.node.fullPath}>
              {scopeContextMenu.node.fullPath}
            </div>
            <button
              type="button"
              role="menuitem"
              className="menu-item"
              data-testid="ctx-scope-add-wave"
              onClick={() => {
                addSignalPaths(scopeContextMenu.node.subtreeSignals.map((s) => s.path));
                setScopeContextMenu(null);
              }}
            >
              <span className="menu-check" />
              <span>Add Scope Signals to Waveform ({scopeContextMenu.node.totalSignalCount})</span>
            </button>
            {multipleScopes && (
              <button
                type="button"
                role="menuitem"
                className="menu-item"
                data-testid="ctx-scope-show-all"
                onClick={() => {
                  setSelectedScope(null);
                  setScopeContextMenu(null);
                }}
              >
                <span className="menu-check" />
                <span>Show All Scopes</span>
              </button>
            )}
            <button
              type="button"
              role="menuitem"
              className="menu-item"
              data-testid="ctx-scope-copy"
              onClick={() => {
                copyTextFallback(scopeContextMenu.node.fullPath);
                onCopyPath?.(scopeContextMenu.node.fullPath);
                setScopeContextMenu(null);
              }}
            >
              <span className="menu-check" />
              <span>Copy Scope Path</span>
            </button>
          </>
        )}
      </PortalMenu>
    </div>
  );
}
