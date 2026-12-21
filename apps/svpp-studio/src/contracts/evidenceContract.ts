// Canonical parsers and normalizers bridging native C++23 `svpp-studio` host JSON
// (`svpp.evidence/1` flat & nested, `svpp.ui_state/1`, `OllamaStatusPayload`,
// `OllamaJobStatus`) into React UI components.

import type {
  ActiveDriverConePayload,
  DiffTracesPayload,
  EvidencePacket,
  FindXOriginPayload,
  FlatConeNode,
  OllamaJobStatus,
  OllamaStatusPayload,
  PacketBranchOutcome,
  PromptIntentKind,
} from "../types";

/** Normalized node rendered by `ConeSchematic` from either flat or nested evidence packets. */
export interface NormalizedConeNode {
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

/** Directed causal edge connecting an upstream driver node to a downstream load node. */
export interface NormalizedConeEdge {
  id: string;
  from: string;
  to: string;
}

/** Title, nodes, and edges ready for ELK.js layout in `ConeSchematic`. */
export interface NormalizedConeGraph {
  title: string;
  nodes: NormalizedConeNode[];
  edges: NormalizedConeEdge[];
}

/** Returns `true` when an `svAgent` prompt intent does not require simulation evidence. */
export function isConversationalIntent(intent?: PromptIntentKind | null): boolean {
  return intent === "conversational" || intent === "general_sv";
}

/**
 * Normalizes both flat native C++23 and nested preview `svpp.evidence/1` packets
 * (`active_driver_cone` / `find_x_origin`) into a uniform DAG for `ConeSchematic`.
 *
 * @param evidence - Latest evidence packet or `null`.
 * @returns Normalized cone graph with title, nodes, and directed edges.
 */
export function normalizeConeGraph(evidence: EvidencePacket | null): NormalizedConeGraph {
  if (!evidence) return { title: "No causal cone active", nodes: [], edges: [] };

  const nodes: NormalizedConeNode[] = [];
  const edges: NormalizedConeEdge[] = [];
  const bySignal = new Map<string, string>();

  if (evidence.kind === "find_x_origin") {
    const p = (evidence.payload ?? null) as Partial<FindXOriginPayload> | null;
    if (p && Array.isArray(p.chain)) {
      const chain = p.chain;
      chain.forEach((step, idx) => {
        const id = `n-${idx}-${step.signal}`;
        const isOrigin =
          (p.origin_signal && step.signal === p.origin_signal) || idx === chain.length - 1;
        const role: NormalizedConeNode["role"] = idx === 0 ? "target" : isOrigin ? "origin" : "hop";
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
        title: `X-Origin: ${p.target ?? "signal"} ← ${p.origin_signal ?? "unknown"} (${p.injection_kind ?? "trace"})`,
        nodes,
        edges,
      };
    }

    // Native C++23 flat `svpp.evidence/1` packet (`cone`, `x_origin_signal`, `x_origin_loc`).
    const cone: FlatConeNode[] = Array.isArray(evidence.cone) ? evidence.cone : [];
    const originSig = evidence.x_origin_signal ?? null;
    cone.forEach((step, idx) => {
      const sig = step.signal ?? step.path ?? `sig_${idx}`;
      const val = step.value ?? "x";
      const id = `n-${idx}-${sig}`;
      const isOrigin = (originSig !== null && sig === originSig) || idx === cone.length - 1;
      const role: NormalizedConeNode["role"] = idx === 0 ? "target" : isOrigin ? "origin" : "hop";
      nodes.push({
        id,
        signal: sig,
        value: val,
        time: step.last_change_time ?? step.time ?? evidence.x_origin_time ?? 0,
        delta: step.delta ?? 0,
        depth: step.depth ?? idx,
        hasX: /[xX]/.test(val),
        hasZ: /[zZ]/.test(val),
        process: step.power_domain ? `UPF:${step.power_domain}` : null,
        loc: step.source_loc ?? step.loc ?? (isOrigin ? (evidence.x_origin_loc ?? null) : null),
        branches: Array.isArray(step.branches) ? step.branches : [],
        role,
      });
      bySignal.set(sig, id);
    });
    cone.forEach((step, idx) => {
      const sig = step.signal ?? step.path ?? `sig_${idx}`;
      const dstId = `n-${idx}-${sig}`;
      const ins = Array.isArray(step.inputs) ? step.inputs : [];
      for (const up of ins) {
        const srcId = bySignal.get(up);
        if (srcId && srcId !== dstId) {
          edges.push({ id: `e-${srcId}-${dstId}`, from: srcId, to: dstId });
        }
      }
      if (ins.length === 0 && idx + 1 < cone.length) {
        const nextSig = cone[idx + 1].signal ?? cone[idx + 1].path ?? `sig_${idx + 1}`;
        const srcId = `n-${idx + 1}-${nextSig}`;
        edges.push({ id: `e-${srcId}-${dstId}`, from: srcId, to: dstId });
      }
    });
    const target = cone[0]?.signal ?? originSig ?? "signal";
    return {
      title: `X-Origin: ${target} ← ${originSig ?? "unknown"}${evidence.x_origin_power_domain ? ` (UPF ${evidence.x_origin_power_domain})` : ""}`,
      nodes,
      edges,
    };
  }

  if (evidence.kind === "active_driver_cone") {
    const p = (evidence.payload ?? null) as Partial<ActiveDriverConePayload> | null;
    if (p && Array.isArray(p.chain)) {
      const chain = p.chain;
      const roots = new Set(p.root_causes ?? []);
      chain.forEach((n, idx) => {
        const id = `n-${idx}-${n.path}`;
        const role: NormalizedConeNode["role"] =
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
        title: `Driver Cone: ${p.target ?? "signal"} @ t=${p.query_time ?? 0} (${chain.length} nodes)`,
        nodes,
        edges,
      };
    }

    const cone: FlatConeNode[] = Array.isArray(evidence.cone) ? evidence.cone : [];
    cone.forEach((n, idx) => {
      const sig = n.signal ?? n.path ?? `sig_${idx}`;
      const val = n.value ?? "";
      const id = `n-${idx}-${sig}`;
      const role: NormalizedConeNode["role"] =
        idx === 0 ? "target" : idx === cone.length - 1 ? "origin" : "hop";
      nodes.push({
        id,
        signal: sig,
        value: val,
        time: n.last_change_time ?? n.time ?? 0,
        delta: n.delta ?? 0,
        depth: n.depth ?? idx,
        hasX: /[xX]/.test(val),
        hasZ: /[zZ]/.test(val),
        process: n.power_domain ? `UPF:${n.power_domain}` : null,
        loc: n.source_loc ?? n.loc ?? null,
        branches: Array.isArray(n.branches) ? n.branches : [],
        role,
      });
      bySignal.set(sig, id);
    });
    cone.forEach((n, idx) => {
      const sig = n.signal ?? n.path ?? `sig_${idx}`;
      const dstId = `n-${idx}-${sig}`;
      for (const up of Array.isArray(n.inputs) ? n.inputs : []) {
        const srcId = bySignal.get(up);
        if (srcId && srcId !== dstId) {
          edges.push({ id: `e-${srcId}-${dstId}`, from: srcId, to: dstId });
        }
      }
    });
    return {
      title: `Driver Cone: ${cone[0]?.signal ?? "signal"} (${cone.length} nodes)`,
      nodes,
      edges,
    };
  }

  return { title: `Active packet: ${evidence.kind}`, nodes: [], edges: [] };
}

/**
 * Normalizes a `diff_traces` evidence packet into a consistent {@link DiffTracesPayload}.
 *
 * @param evidence - Active evidence packet or `null`.
 * @returns Normalized diff payload, or `null` if the packet is not a `diff_traces` result.
 */
export function normalizeDiffTracesPayload(
  evidence: EvidencePacket | null,
): DiffTracesPayload | null {
  if (!evidence || evidence.kind !== "diff_traces") return null;
  if (evidence.payload && typeof evidence.payload === "object") {
    const p = evidence.payload as unknown as Partial<DiffTracesPayload>;
    return {
      equivalent: p.equivalent ?? (p.divergences?.length ?? 0) === 0,
      compared_ports: p.compared_ports ?? 0,
      t_div: p.t_div ?? null,
      divergences: Array.isArray(p.divergences) ? p.divergences : [],
      x_guard_violations: Array.isArray(p.x_guard_violations) ? p.x_guard_violations : [],
      local_causal_cone: Array.isArray(p.local_causal_cone) ? p.local_causal_cone : [],
    };
  }
  const diffs = Array.isArray(evidence.diffs) ? evidence.diffs : [];
  return {
    equivalent: diffs.length === 0,
    compared_ports: diffs.length,
    t_div: evidence.first_divergence_time ?? diffs[0]?.time ?? null,
    divergences: diffs.map((d) => ({
      time: d.time ?? 0,
      ref_signal: d.path ?? "",
      dut_signal: d.path ?? "",
      ref_value: d.lhs ?? "",
      dut_value: d.rhs ?? "",
      kind: d.classification,
    })),
    x_guard_violations: diffs
      .filter((d) => d.classification === "x_mismatch")
      .map((d) => ({
        time: d.time ?? 0,
        ref_signal: d.path ?? "",
        dut_signal: d.path ?? "",
        dut_value: d.rhs ?? "",
      })),
    local_causal_cone: [],
  };
}

/**
 * Extracts all evaluated RTL branch predicates (`if`/`case`) carried inside an evidence packet.
 *
 * @param evidence - Active evidence packet or `null`.
 * @returns Flat list of branch outcome records for `SourceView` branch pills.
 */
export function extractBranchOutcomes(evidence: EvidencePacket | null): PacketBranchOutcome[] {
  if (!evidence) return [];
  const out: PacketBranchOutcome[] = [];
  const payload = evidence.payload as
    | {
        chain?: { branches?: PacketBranchOutcome[] }[];
        origin_branches?: PacketBranchOutcome[];
      }
    | undefined;
  if (Array.isArray(payload?.origin_branches)) {
    out.push(...payload.origin_branches);
  }
  for (const n of payload?.chain ?? []) {
    if (Array.isArray(n.branches)) out.push(...n.branches);
  }
  for (const n of evidence.cone ?? []) {
    if (Array.isArray(n.branches)) out.push(...n.branches);
  }
  return out;
}

/** Formats a concise metadata badge summarizing an evidence packet's kind and size. */
export function extractEvidenceMetaLabel(evidence: EvidencePacket): string {
  if (evidence.token_estimate != null) {
    return `${evidence.kind} · ~${evidence.token_estimate}/${evidence.max_tokens ?? 1024} tok`;
  }
  if (Array.isArray(evidence.cone)) {
    return `${evidence.kind} · ${evidence.cone.length} nodes${evidence.x_origin_signal ? ` · origin=${evidence.x_origin_signal}` : ""}`;
  }
  if (Array.isArray(evidence.signals)) {
    return `${evidence.kind} · ${evidence.signals.length}/${evidence.total_matched ?? evidence.signals.length} signals`;
  }
  if (Array.isArray(evidence.series)) {
    return `${evidence.kind} · ${evidence.series.length} series`;
  }
  if (Array.isArray(evidence.diffs)) {
    return `${evidence.kind} · ${evidence.diffs.length} diffs`;
  }
  return evidence.kind;
}

/** Validates and parses a raw host payload into an {@link OllamaStatusPayload}. */
export function parseOllamaStatus(raw: unknown): OllamaStatusPayload | null {
  if (!raw || typeof raw !== "object") return null;
  const r = raw as Record<string, unknown>;
  if (typeof r.reachable !== "boolean" || typeof r.url !== "string") return null;
  return {
    checked: typeof r.checked === "boolean" ? r.checked : true,
    reachable: r.reachable,
    url: r.url,
    host: typeof r.host === "string" ? r.host : "127.0.0.1",
    port: typeof r.port === "number" ? r.port : 11434,
    models: Array.isArray(r.models) ? r.models.filter((m): m is string => typeof m === "string") : [],
    model_infos: Array.isArray(r.model_infos)
      ? (r.model_infos as OllamaStatusPayload["model_infos"])
      : undefined,
    fast_model: typeof r.fast_model === "string" ? r.fast_model : null,
    coder_model: typeof r.coder_model === "string" ? r.coder_model : null,
    selected_model: typeof r.selected_model === "string" ? r.selected_model : null,
    active_model: typeof r.active_model === "string" ? r.active_model : null,
    error: typeof r.error === "string" ? r.error : null,
    checked_at_ms: typeof r.checked_at_ms === "number" ? r.checked_at_ms : 0,
  };
}

/** Validates and parses a raw host payload into an {@link OllamaJobStatus}. */
export function parseOllamaJob(raw: unknown): OllamaJobStatus | null {
  if (!raw || typeof raw !== "object") return null;
  const r = raw as Record<string, unknown>;
  if (typeof r.status !== "string") return null;
  return {
    job_id: typeof r.job_id === "string" ? r.job_id : "",
    thread_id: typeof r.thread_id === "string" ? r.thread_id : undefined,
    status: r.status as OllamaJobStatus["status"],
    mode: r.mode === "diagnose" ? "diagnose" : "ask",
    intent: (typeof r.intent === "string" ? r.intent : "conversational") as PromptIntentKind,
    used_evidence: Boolean(r.used_evidence),
    model: typeof r.model === "string" ? r.model : "",
    headline: typeof r.headline === "string" ? r.headline : "",
    detail: typeof r.detail === "string" ? r.detail : "",
    partial_text: typeof r.partial_text === "string" ? r.partial_text : "",
    citations: Array.isArray(r.citations)
      ? r.citations.filter((c): c is string => typeof c === "string")
      : [],
    tool_calls: Array.isArray(r.tool_calls)
      ? (r.tool_calls as OllamaJobStatus["tool_calls"])
      : undefined,
    metrics:
      r.metrics && typeof r.metrics === "object"
        ? (r.metrics as OllamaJobStatus["metrics"])
        : undefined,
    tools_fallback_used: Boolean(r.tools_fallback_used),
    error: typeof r.error === "string" ? r.error : null,
    cancelled: Boolean(r.cancelled),
    updated_at_ms: typeof r.updated_at_ms === "number" ? r.updated_at_ms : 0,
  };
}
