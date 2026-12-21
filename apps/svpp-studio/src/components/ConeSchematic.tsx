// Interactive ELK.js Causal Cone & X-Origin Schematic Viewer:
// Auto-lays out backward causality / X-origin DAGs from `svpp.evidence/1`
// showing typed hardware badges (FF/COMB/PORT/NET), evaluated branch predicates,
// clickable `file:line` jump chips, floating zoom/fit controls, and hover path highlighting.

import { useCallback, useEffect, useMemo, useRef, useState } from "react";
import ELK, { type ElkNode } from "elkjs/lib/elk.bundled.js";
import {
  normalizeConeGraph,
  type NormalizedConeEdge,
  type NormalizedConeNode,
} from "../contracts/evidenceContract";
import type { EvidencePacket } from "../types";

type ConeGraphNode = NormalizedConeNode;
type ConeGraphEdge = NormalizedConeEdge;

interface LaidNode extends ConeGraphNode {
  x: number;
  y: number;
  w: number;
  h: number;
}

interface LaidEdge extends ConeGraphEdge {
  points: { x: number; y: number }[];
}

const elk = new ELK();
const NODE_W = 248;

function nodeHeight(n: ConeGraphNode): number {
  return 80 + Math.min(2, n.branches.length) * 19;
}

function inferHardwareBadge(n: ConeGraphNode): { label: string; cls: string } {
  const proc = (n.process ?? "").toLowerCase();
  if (proc.includes("always_ff") || proc.includes("_ff") || proc.includes("reg") || proc.includes("flop")) {
    return { label: "FF", cls: "badge-ff" };
  }
  if (proc.includes("always_comb") || proc.includes("assign") || proc.includes("comb")) {
    return { label: "COMB", cls: "badge-comb" };
  }
  if (proc.includes("port") || proc.includes("input") || proc.includes("output")) {
    return { label: "PORT", cls: "badge-port" };
  }
  return { label: "NET", cls: "badge-net" };
}

function shortLoc(loc: string | null): string {
  if (!loc) return "unattributed";
  const slash = loc.lastIndexOf("/");
  return slash >= 0 ? loc.slice(slash + 1) : loc;
}

function truncateText(s: string, maxChars: number): string {
  return s.length > maxChars ? `${s.slice(0, maxChars - 1)}…` : s;
}

function buildConeGraph(evidence: EvidencePacket | null): {
  title: string;
  nodes: ConeGraphNode[];
  edges: ConeGraphEdge[];
} {
  return normalizeConeGraph(evidence);
}

function fallbackLayout(nodes: ConeGraphNode[], edges: ConeGraphEdge[]): {
  width: number;
  height: number;
  nodes: LaidNode[];
  edges: LaidEdge[];
} {
  const byDepth = new Map<number, ConeGraphNode[]>();
  for (const n of nodes) {
    const arr = byDepth.get(n.depth) ?? [];
    arr.push(n);
    byDepth.set(n.depth, arr);
  }
  // Left-to-right: deepest (root cause) on the left, target (depth 0) on the right.
  const depths = Array.from(byDepth.keys()).sort((a, b) => b - a);
  const pos = new Map<string, LaidNode>();
  let curX = 28;
  let maxH = 220;

  for (const d of depths) {
    const col = byDepth.get(d) ?? [];
    let curY = 28;
    for (const n of col) {
      const w = NODE_W;
      const h = nodeHeight(n);
      pos.set(n.id, { ...n, x: curX, y: curY, w, h });
      curY += h + 28;
    }
    maxH = Math.max(maxH, curY + 24);
    curX += NODE_W + 64;
  }

  const laidEdges: LaidEdge[] = edges
    .map((e) => {
      const s = pos.get(e.from);
      const t = pos.get(e.to);
      if (!s || !t) return null;
      const x1 = s.x + s.w;
      const y1 = s.y + s.h / 2;
      const x2 = t.x;
      const y2 = t.y + t.h / 2;
      const mx = (x1 + x2) / 2;
      return {
        ...e,
        points: [
          { x: x1, y: y1 },
          { x: mx, y: y1 },
          { x: mx, y: y2 },
          { x: x2, y: y2 },
        ],
      };
    })
    .filter((x): x is LaidEdge => x !== null);

  return { width: Math.max(480, curX + 20), height: maxH, nodes: Array.from(pos.values()), edges: laidEdges };
}

function collectConnectedPath(focusId: string | null, edges: LaidEdge[]): { nodes: Set<string>; edges: Set<string> } {
  const nodeSet = new Set<string>();
  const edgeSet = new Set<string>();
  if (!focusId) return { nodes: nodeSet, edges: edgeSet };
  nodeSet.add(focusId);

  // Traverse upstream (origin -> focus) and downstream (focus -> target)
  const walk = (dir: "up" | "down") => {
    const q = [focusId];
    const visited = new Set<string>([focusId]);
    while (q.length > 0) {
      const cur = q.shift()!;
      for (const e of edges) {
        const match = dir === "up" ? e.to === cur : e.from === cur;
        if (!match) continue;
        edgeSet.add(e.id);
        const nxt = dir === "up" ? e.from : e.to;
        nodeSet.add(nxt);
        if (!visited.has(nxt)) {
          visited.add(nxt);
          q.push(nxt);
        }
      }
    }
  };
  walk("up");
  walk("down");
  return { nodes: nodeSet, edges: edgeSet };
}

/**
 * Interactive ELK.js causal cone and X-origin schematic viewer (`svCone`).
 *
 * Lays out backward causality DAGs from `svpp.evidence/1` packets with typed
 * hardware badges, branch predicates, hover path highlighting, and zoom controls.
 */
export function ConeSchematic({
  evidence,
  onFocusNode,
}: {
  evidence: EvidencePacket | null;
  onFocusNode: (signal: string, time: number, loc: string | null) => void;
}) {
  const graph = useMemo(() => buildConeGraph(evidence), [evidence]);
  const [layout, setLayout] = useState(() => fallbackLayout(graph.nodes, graph.edges));
  const [selectedId, setSelectedId] = useState<string | null>(null);
  const [hoveredId, setHoveredId] = useState<string | null>(null);
  const [zoom, setZoom] = useState(1);
  const wrapRef = useRef<HTMLDivElement>(null);

  useEffect(() => {
    const initial = fallbackLayout(graph.nodes, graph.edges);
    setLayout(initial);
    if (!graph.nodes.length) return;

    let cancelled = false;
    const elkInput: ElkNode = {
      id: "root",
      layoutOptions: {
        "elk.algorithm": "layered",
        "elk.direction": "RIGHT",
        "elk.layered.spacing.nodeNodeBetweenLayers": "64",
        "elk.spacing.nodeNode": "28",
        "elk.edgeRouting": "ORTHOGONAL",
        "elk.padding": "[top=24,left=24,bottom=44,right=24]",
      },
      children: graph.nodes.map((n) => ({
        id: n.id,
        width: NODE_W,
        height: nodeHeight(n),
      })),
      edges: graph.edges.map((e) => ({
        id: e.id,
        sources: [e.from],
        targets: [e.to],
      })),
    };

    elk
      .layout(elkInput)
      .then((res) => {
        if (cancelled) return;
        const nodeMap = new Map(graph.nodes.map((n) => [n.id, n]));
        const laidNodes: LaidNode[] = (res.children ?? [])
          .map((c) => {
            const orig = nodeMap.get(c.id);
            if (!orig) return null;
            return {
              ...orig,
              x: c.x ?? 0,
              y: c.y ?? 0,
              w: c.width ?? NODE_W,
              h: c.height ?? 84,
            };
          })
          .filter((x): x is LaidNode => x !== null);

        const posMap = new Map(laidNodes.map((n) => [n.id, n]));
        const laidEdges: LaidEdge[] = (res.edges ?? []).map((e) => {
          const pts: { x: number; y: number }[] = [];
          for (const sec of e.sections ?? []) {
            pts.push(sec.startPoint);
            for (const bp of sec.bendPoints ?? []) pts.push(bp);
            pts.push(sec.endPoint);
          }
          if (pts.length < 2) {
            const origEdge = graph.edges.find((ge) => ge.id === e.id);
            const s = origEdge ? posMap.get(origEdge.from) : undefined;
            const t = origEdge ? posMap.get(origEdge.to) : undefined;
            if (s && t) {
              pts.push({ x: s.x + s.w, y: s.y + s.h / 2 }, { x: t.x, y: t.y + t.h / 2 });
            }
          }
          return {
            id: e.id,
            from: e.sources[0] ?? "",
            to: e.targets[0] ?? "",
            points: pts,
          };
        });

        setLayout({
          width: Math.max(460, Math.ceil(res.width ?? 640)),
          height: Math.max(220, Math.ceil(res.height ?? 280)),
          nodes: laidNodes,
          edges: laidEdges,
        });
      })
      .catch(() => {
        // Keep deterministic fallback layout if ELK fails in restricted environments.
        if (!cancelled) {
          setLayout(initial);
        }
      });

    return () => {
      cancelled = true;
    };
  }, [graph]);

  const fitToView = useCallback(() => {
    const el = wrapRef.current;
    if (!el || layout.width <= 0 || layout.height <= 0) return;
    const vw = Math.max(240, el.clientWidth - 24);
    const vh = Math.max(140, el.clientHeight - 24);
    const next = Math.max(0.45, Math.min(1.4, Math.min(vw / layout.width, vh / layout.height)));
    setZoom(Math.round(next * 100) / 100);
  }, [layout.width, layout.height]);

  const selectedNode = layout.nodes.find((n) => n.id === selectedId) ?? layout.nodes[0] ?? null;

  const { hasIn, hasOut } = useMemo(() => {
    const inS = new Set<string>();
    const outS = new Set<string>();
    for (const e of layout.edges) {
      outS.add(e.from);
      inS.add(e.to);
    }
    return { hasIn: inS, hasOut: outS };
  }, [layout.edges]);

  const activePath = useMemo(
    () => collectConnectedPath(hoveredId ?? selectedId, layout.edges),
    [hoveredId, selectedId, layout.edges],
  );

  const onConeKeyDown = (e: React.KeyboardEvent<HTMLDivElement>) => {
    if (e.metaKey || e.ctrlKey || e.altKey) return;
    if (e.key === "+" || e.key === "=") {
      e.preventDefault();
      setZoom((z) => Math.min(1.8, Math.round((z + 0.15) * 100) / 100));
      return;
    }
    if (e.key === "-" || e.key === "_") {
      e.preventDefault();
      setZoom((z) => Math.max(0.45, Math.round((z - 0.15) * 100) / 100));
      return;
    }
    if (e.key === "0") {
      e.preventDefault();
      setZoom(1);
      return;
    }
    if (e.key.toLowerCase() === "f") {
      e.preventDefault();
      fitToView();
      return;
    }
    if (layout.nodes.length === 0) return;
    const curIdx = selectedNode ? layout.nodes.findIndex((n) => n.id === selectedNode.id) : 0;
    if (e.key === "ArrowRight" || e.key === "ArrowDown") {
      e.preventDefault();
      const next = layout.nodes[(curIdx + 1) % layout.nodes.length];
      if (next) setSelectedId(next.id);
      return;
    }
    if (e.key === "ArrowLeft" || e.key === "ArrowUp") {
      e.preventDefault();
      const prev = layout.nodes[(curIdx - 1 + layout.nodes.length) % layout.nodes.length];
      if (prev) setSelectedId(prev.id);
      return;
    }
    if (e.key === "Home") {
      e.preventDefault();
      setSelectedId(layout.nodes[0].id);
      return;
    }
    if (e.key === "End") {
      e.preventDefault();
      setSelectedId(layout.nodes[layout.nodes.length - 1].id);
      return;
    }
    if ((e.key === "Enter" || e.key === " ") && selectedNode) {
      e.preventDefault();
      onFocusNode(selectedNode.signal, selectedNode.time, selectedNode.loc);
    }
  };

  return (
    <div
      className="schematic-pane"
      data-testid="cone-schematic"
      tabIndex={0}
      onKeyDown={onConeKeyDown}
    >
      <div className="pane-bar cone-header-bar">
        <span className="mono small strong ellipsis cone-title" title={graph.title}>
          {graph.title}
        </span>
        <span className="schematic-legend small">
          <span className="leg-item">
            <span className="leg-dot leg-origin" /> Origin
          </span>
          <span className="leg-item">
            <span className="leg-dot leg-causal" /> Target
          </span>
        </span>
      </div>

      {layout.nodes.length === 0 ? (
        <p className="empty small">
          Click <strong>Cone</strong> or <strong>X?</strong> on any signal to build an ELK.js causal schematic.
        </p>
      ) : (
        <>
          <div className="schematic-stage">
            <div ref={wrapRef} className="schematic-svg-wrap">
              <svg
                width={Math.round(layout.width * zoom)}
                height={Math.round(layout.height * zoom)}
                viewBox={`0 0 ${layout.width} ${layout.height}`}
                role="img"
                aria-label="Causal driver cone schematic"
              >
                <defs>
                  <marker
                    id="svpp-arrow"
                    viewBox="0 0 10 10"
                    refX="8"
                    refY="5"
                    markerWidth="6"
                    markerHeight="6"
                    orient="auto-start-reverse"
                  >
                    <path d="M 0 1 L 10 5 L 0 9 z" fill="var(--border-strong)" />
                  </marker>
                  <marker
                    id="svpp-arrow-hi"
                    viewBox="0 0 10 10"
                    refX="8"
                    refY="5"
                    markerWidth="6"
                    markerHeight="6"
                    orient="auto-start-reverse"
                  >
                    <path d="M 0 1 L 10 5 L 0 9 z" fill="var(--accent)" />
                  </marker>
                </defs>

                {layout.edges.map((e) => {
                  const isHi = activePath.edges.has(e.id);
                  const isDim = hoveredId !== null && !isHi;
                  return (
                    <polyline
                      key={e.id}
                      fill="none"
                      stroke={isHi ? "var(--accent)" : "var(--border-strong)"}
                      strokeWidth={isHi ? 2.1 : 1.5}
                      strokeOpacity={isDim ? 0.3 : 1}
                      markerEnd={isHi ? "url(#svpp-arrow-hi)" : "url(#svpp-arrow)"}
                      points={e.points.map((p) => `${p.x},${p.y}`).join(" ")}
                    />
                  );
                })}

                {layout.nodes.map((n) => {
                  const isSel = selectedNode?.id === n.id;
                  const isHov = hoveredId === n.id;
                  const isDim = hoveredId !== null && !activePath.nodes.has(n.id);
                  const badge = inferHardwareBadge(n);
                  const leafName = n.signal.split(".").pop() ?? n.signal;
                  const badgeW = badge.label.length * 6.5 + 10;
                  const valText = truncateText(n.value, 12);
                  const valPillW = Math.max(36, valText.length * 6.4 + 12);
                  const locLabel = truncateText(shortLoc(n.loc), 20);
                  const locPillW = Math.min(138, Math.max(58, locLabel.length * 5.8 + 12));
                  const roleStroke =
                    n.role === "origin"
                      ? "var(--st-error)"
                      : n.role === "target"
                        ? "var(--st-cex)"
                        : "var(--border-strong)";

                  return (
                    <g
                      key={n.id}
                      transform={`translate(${n.x},${n.y})`}
                      data-testid={`cone-node-${n.id}`}
                      data-selected={isSel ? "true" : undefined}
                      className={`schem-node ${isSel ? "cone-node-kbd-focused" : ""} ${isDim ? "schem-node-dim" : ""}`}
                      onMouseEnter={() => setHoveredId(n.id)}
                      onMouseLeave={() => setHoveredId((prev) => (prev === n.id ? null : prev))}
                      onClick={() => {
                        setSelectedId(n.id);
                        onFocusNode(n.signal, n.time, n.loc);
                      }}
                    >
                      <title>{`${n.signal} = ${n.value} @ t=${n.time} (δ${n.delta})${n.loc ? ` · ${n.loc}` : ""}`}</title>
                      <rect
                        width={n.w}
                        height={n.h}
                        rx={4}
                        className="schem-card-bg"
                        stroke={isSel || isHov ? "var(--accent)" : roleStroke}
                        strokeWidth={isSel ? 2 : isHov ? 1.7 : 1.3}
                      />
                      <rect
                        x={0.5}
                        y={0.5}
                        width={4}
                        height={n.h - 1}
                        rx={1.5}
                        fill={roleStroke}
                      />

                      {/* Port terminal dots */}
                      {hasIn.has(n.id) && (
                        <circle cx={0} cy={n.h / 2} r={3} className="schem-port-dot" />
                      )}
                      {hasOut.has(n.id) && (
                        <circle cx={n.w} cy={n.h / 2} r={3} className="schem-port-dot" />
                      )}

                      {/* Typed hardware badge (FF / COMB / PORT / NET) */}
                      <rect
                        x={12}
                        y={9}
                        width={badgeW}
                        height={16}
                        rx={3}
                        className={`schem-badge-rect ${badge.cls}`}
                      />
                      <text
                        x={12 + badgeW / 2}
                        y={20}
                        textAnchor="middle"
                        className={`schem-badge-text mono ${badge.cls}`}
                      >
                        {badge.label}
                      </text>

                      {/* Leaf signal name */}
                      <text x={18 + badgeW} y={21} className="schem-sig mono">
                        {truncateText(leafName, 14)}
                      </text>

                      {/* Semantic value pill */}
                      <rect
                        x={n.w - valPillW - 10}
                        y={8}
                        width={valPillW}
                        height={18}
                        rx={4}
                        className={`schem-val-pill ${n.hasX ? "val-x" : n.hasZ ? "val-z" : n.value.endsWith("'b1") || n.value === "1" ? "val-one" : ""}`}
                      />
                      <text
                        x={n.w - 10 - valPillW / 2}
                        y={20.5}
                        textAnchor="middle"
                        className={`schem-val mono ${n.hasX ? "val-x" : n.hasZ ? "val-z" : n.value.endsWith("'b1") || n.value === "1" ? "val-one" : ""}`}
                      >
                        {valText}
                      </text>

                      {/* Subtle divider */}
                      <line x1={12} y1={32} x2={n.w - 10} y2={32} className="schem-divider" />

                      {/* Timing + process metadata */}
                      <text x={12} y={46} className="schem-meta mono">
                        {truncateText(`t=${n.time} · δ${n.delta} · ${n.process ?? "net"}`, 32)}
                      </text>

                      {/* Clickable file:line jump chip */}
                      <g
                        className="schem-loc-chip"
                        onClick={(ev) => {
                          ev.stopPropagation();
                          setSelectedId(n.id);
                          onFocusNode(n.signal, n.time, n.loc);
                        }}
                      >
                        <rect x={12} y={53} width={locPillW} height={17} rx={3} className="schem-loc-bg" />
                        <text x={18} y={64.5} className="schem-loc mono">
                          {locLabel}
                        </text>
                      </g>

                      {/* Evaluated branch predicates */}
                      {n.branches.slice(0, 2).map((br, bi) => (
                        <g key={bi} transform={`translate(12, ${84 + bi * 18})`}>
                          <rect
                            x={0}
                            y={-9}
                            width={15}
                            height={13}
                            rx={2.5}
                            className={`schem-br-tag ${br.taken ? "taken" : "not-taken"}`}
                          />
                          <text
                            x={7.5}
                            y={0.5}
                            textAnchor="middle"
                            className={`schem-br-tag-txt mono ${br.taken ? "taken" : "not-taken"}`}
                          >
                            {br.taken ? "T" : "F"}
                          </text>
                          <text x={20} y={0.5} className="schem-branch mono">
                            {truncateText(`${br.kind} (${br.condition}) = ${br.evaluated}`, 30)}
                          </text>
                        </g>
                      ))}
                    </g>
                  );
                })}
              </svg>
            </div>

            {/* Floating bottom-right canvas zoom & fit bar */}
            <div className="cone-floating-zoom" role="group" aria-label="Schematic zoom controls">
              <button
                type="button"
                className="cone-zoom-btn mono"
                aria-label="Zoom out schematic"
                title="Zoom out (−)"
                onClick={() => setZoom((z) => Math.max(0.45, Math.round((z - 0.15) * 100) / 100))}
              >
                −
              </button>
              <button
                type="button"
                className="cone-zoom-btn cone-zoom-pct mono"
                title="Reset zoom to 100% (0)"
                onClick={() => setZoom(1)}
              >
                {Math.round(zoom * 100)}%
              </button>
              <button
                type="button"
                className="cone-zoom-btn mono"
                aria-label="Zoom in schematic"
                title="Zoom in (+)"
                onClick={() => setZoom((z) => Math.min(1.8, Math.round((z + 0.15) * 100) / 100))}
              >
                +
              </button>
              <span className="cone-zoom-sep" aria-hidden="true" />
              <button
                type="button"
                className="cone-zoom-btn cone-zoom-fit"
                title="Fit schematic to pane (F)"
                onClick={fitToView}
              >
                Fit
              </button>
            </div>
          </div>

          {selectedNode && (
            <div className="schematic-inspector small mono">
              <span className="strong ellipsis">{selectedNode.signal}</span>
              <span className={`inspector-val-pill ${selectedNode.hasX ? "val-x" : ""}`}>
                {selectedNode.value}
              </span>
              <span className="muted">t={selectedNode.time}</span>
              {selectedNode.loc && (
                <button
                  type="button"
                  className="link mono small ellipsis"
                  onClick={() => onFocusNode(selectedNode.signal, selectedNode.time, selectedNode.loc)}
                >
                  {selectedNode.loc}
                </button>
              )}
            </div>
          )}
        </>
      )}
    </div>
  );
}
