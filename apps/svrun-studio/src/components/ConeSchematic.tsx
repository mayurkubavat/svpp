// Interactive ELK.js Causal Cone & X-Origin Schematic Viewer:
// Auto-lays out backward causality / X-origin DAGs from `svrun.evidence/1`
// showing driving processes, evaluated branch predicates (`if`/`case`/`ternary`),
// `file:line` labels, pan/zoom, and click-to-focus waveform + RTL source.

import { useEffect, useMemo, useState } from "react";
import ELK, { type ElkNode } from "elkjs/lib/elk.bundled.js";
import type {
  ActiveDriverConePayload,
  EvidencePacket,
  FindXOriginPayload,
  PacketBranchOutcome,
} from "../types";

interface ConeGraphNode {
  id: string;
  signal: string;
  value: string;
  time: number;
  delta: number;
  depth: number;
  hasX: boolean;
  hasZ: boolean;
  process: string | null;
  loc: string | null;
  branches: PacketBranchOutcome[];
  role: "target" | "hop" | "origin";
}

interface ConeGraphEdge {
  id: string;
  from: string;
  to: string;
}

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

function buildConeGraph(evidence: EvidencePacket | null): {
  title: string;
  nodes: ConeGraphNode[];
  edges: ConeGraphEdge[];
} {
  if (!evidence) return { title: "No causal cone active", nodes: [], edges: [] };

  const nodes: ConeGraphNode[] = [];
  const edges: ConeGraphEdge[] = [];
  const bySignal = new Map<string, string>();

  if (evidence.kind === "find_x_origin") {
    const p = evidence.payload as unknown as FindXOriginPayload;
    const chain = Array.isArray(p.chain) ? p.chain : [];
    chain.forEach((step, idx) => {
      const id = `n-${idx}-${step.signal}`;
      const isOrigin =
        (p.origin_signal && step.signal === p.origin_signal) || idx === chain.length - 1;
      const role: ConeGraphNode["role"] = idx === 0 ? "target" : isOrigin ? "origin" : "hop";
      nodes.push({
        id,
        signal: step.signal,
        value: step.value,
        time: step.time,
        delta: step.delta,
        depth: step.depth,
        hasX: step.has_x,
        hasZ: step.has_z,
        process: step.process,
        loc: step.loc,
        branches: step.branches ?? [],
        role,
      });
      bySignal.set(step.signal, id);
    });
    // Connect upstream -> downstream (left-to-right causality flow).
    chain.forEach((step, idx) => {
      const dstId = `n-${idx}-${step.signal}`;
      for (const up of step.x_inputs ?? []) {
        const srcId = bySignal.get(up);
        if (srcId && srcId !== dstId) {
          edges.push({ id: `e-${srcId}-${dstId}`, from: srcId, to: dstId });
        }
      }
      if ((step.x_inputs ?? []).length === 0 && idx + 1 < chain.length) {
        const srcId = `n-${idx + 1}-${chain[idx + 1].signal}`;
        edges.push({ id: `e-${srcId}-${dstId}`, from: srcId, to: dstId });
      }
    });
    return {
      title: `X-Origin: ${p.target} ← ${p.origin_signal ?? "unknown"} (${p.injection_kind ?? "trace"})`,
      nodes,
      edges,
    };
  }

  if (evidence.kind === "active_driver_cone") {
    const p = evidence.payload as unknown as ActiveDriverConePayload;
    const chain = Array.isArray(p.chain) ? p.chain : [];
    const roots = new Set(p.root_causes ?? []);
    chain.forEach((n, idx) => {
      const id = `n-${idx}-${n.path}`;
      const role: ConeGraphNode["role"] =
        idx === 0 ? "target" : roots.has(n.path) ? "origin" : "hop";
      nodes.push({
        id,
        signal: n.path,
        value: n.value,
        time: n.time,
        delta: n.delta,
        depth: n.depth,
        hasX: n.has_x,
        hasZ: n.has_z,
        process: n.process,
        loc: n.loc,
        branches: n.branches ?? [],
        role,
      });
      bySignal.set(n.path, id);
    });
    chain.forEach((n, idx) => {
      const dstId = `n-${idx}-${n.path}`;
      for (const up of n.upstream ?? []) {
        const srcId = bySignal.get(up);
        if (srcId && srcId !== dstId) {
          edges.push({ id: `e-${srcId}-${dstId}`, from: srcId, to: dstId });
        }
      }
    });
    return {
      title: `Driver Cone: ${p.target} @ t=${p.query_time} (${chain.length} nodes)`,
      nodes,
      edges,
    };
  }

  return { title: `Active packet: ${evidence.kind}`, nodes: [], edges: [] };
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
      const w = 228;
      const h = 74 + Math.min(2, n.branches.length) * 18;
      pos.set(n.id, { ...n, x: curX, y: curY, w, h });
      curY += h + 28;
    }
    maxH = Math.max(maxH, curY + 24);
    curX += 290;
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
  const [zoom, setZoom] = useState(1);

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
        "elk.padding": "[top=24,left=24,bottom=24,right=24]",
      },
      children: graph.nodes.map((n) => ({
        id: n.id,
        width: 228,
        height: 74 + Math.min(2, n.branches.length) * 18,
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
              w: c.width ?? 228,
              h: c.height ?? 78,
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
      });

    return () => {
      cancelled = true;
    };
  }, [graph]);

  const selectedNode = layout.nodes.find((n) => n.id === selectedId) ?? layout.nodes[0] ?? null;

  return (
    <div className="schematic-pane" data-testid="cone-schematic">
      <div className="pane-bar">
        <span className="mono small strong ellipsis">{graph.title}</span>
        <span className="spacer" />
        <span className="schematic-legend small">
          <span className="leg-dot leg-origin" /> Origin
          <span className="leg-dot leg-causal" /> Target
        </span>
        <button type="button" className="btn small" onClick={() => setZoom((z) => Math.min(1.8, z + 0.15))}>
          +
        </button>
        <button type="button" className="btn small" onClick={() => setZoom((z) => Math.max(0.55, z - 0.15))}>
          −
        </button>
        <button type="button" className="btn small" onClick={() => setZoom(1)}>
          1:1
        </button>
      </div>

      {layout.nodes.length === 0 ? (
        <p className="empty small">
          Click <strong>Cone</strong> or <strong>X?</strong> on any signal to build an ELK.js causal schematic.
        </p>
      ) : (
        <>
          <div className="schematic-svg-wrap">
            <svg
              width={layout.width * zoom}
              height={layout.height * zoom}
              viewBox={`0 0 ${layout.width} ${layout.height}`}
              role="img"
              aria-label="Causal driver cone schematic"
            >
              <defs>
                <marker
                  id="svrun-arrow"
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

              {layout.edges.map((e) => (
                <polyline
                  key={e.id}
                  fill="none"
                  stroke="var(--accent)"
                  strokeWidth={1.75}
                  markerEnd="url(#svrun-arrow)"
                  points={e.points.map((p) => `${p.x},${p.y}`).join(" ")}
                />
              ))}

              {layout.nodes.map((n) => {
                const isSel = selectedNode?.id === n.id;
                const stroke =
                  n.role === "origin"
                    ? "var(--st-error)"
                    : n.role === "target"
                      ? "var(--st-cex)"
                      : "var(--border-strong)";
                return (
                  <g
                    key={n.id}
                    transform={`translate(${n.x},${n.y})`}
                    className="schem-node"
                    onClick={() => {
                      setSelectedId(n.id);
                      onFocusNode(n.signal, n.time, n.loc);
                    }}
                  >
                    <rect
                      width={n.w}
                      height={n.h}
                      rx={6}
                      fill="var(--surface)"
                      stroke={isSel ? "var(--accent)" : stroke}
                      strokeWidth={isSel ? 2.2 : 1.4}
                    />
                    <rect
                      width={6}
                      height={n.h}
                      rx={3}
                      fill={stroke}
                    />
                    <text x={14} y={18} className="schem-sig mono">
                      {n.signal.split(".").pop() ?? n.signal}
                    </text>
                    <text
                      x={n.w - 10}
                      y={18}
                      textAnchor="end"
                      className={`schem-val mono ${n.hasX ? "val-x" : n.hasZ ? "val-z" : ""}`}
                    >
                      {n.value}
                    </text>
                    <text x={14} y={35} className="schem-meta mono">
                      t={n.time} (δ{n.delta}) · {n.process ?? "net"}
                    </text>
                    <text x={14} y={51} className="schem-loc mono">
                      {n.loc ?? "unattributed"}
                    </text>
                    {n.branches.slice(0, 2).map((br, bi) => (
                      <text key={bi} x={14} y={67 + bi * 16} className="schem-branch mono">
                        {br.kind} ({br.condition}) = {br.evaluated} [{br.taken ? "T" : "F"}]
                      </text>
                    ))}
                  </g>
                );
              })}
            </svg>
          </div>

          {selectedNode && (
            <div className="schematic-inspector small mono">
              <span className="strong">{selectedNode.signal}</span>
              <span className={selectedNode.hasX ? "val-x" : ""}>{selectedNode.value}</span>
              <span className="muted">t={selectedNode.time}</span>
              {selectedNode.loc && (
                <button
                  type="button"
                  className="link mono small"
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
