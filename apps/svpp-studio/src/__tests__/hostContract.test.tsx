// Live C++23 Host <-> React UI Contract Test Suite.
// Validates genuine JSON payloads emitted by `apps/svpp-studio/host` (`StudioController`
// and `WaveDb::EvidencePacket::ToJson()`) against TypeScript parsers, SSE transport,
// and React components so host-vs-UI schema drift is caught automatically in CI.

import { fireEvent, render, screen } from "@testing-library/react";
import { describe, expect, it, vi } from "vitest";
import { connectLiveEventStream } from "../backend";
import { invoke, invokeEndpoint, isNativeInProcessBridge } from "../backend/rpcTransport";
import { ConeSchematic } from "../components/ConeSchematic";
import { EvidenceConsole } from "../components/EvidenceConsole";
import { ProposalsCopilot } from "../components/ProposalsCopilot";
import {
  extractBranchOutcomes,
  extractEvidenceMetaLabel,
  normalizeConeGraph,
  normalizeDiffTracesPayload,
  parseOllamaJob,
  parseOllamaStatus,
} from "../contracts/evidenceContract";
import type {
  CopilotMessage,
  EvidencePacket,
  OllamaChunkEvent,
  OllamaJobStatus,
  OllamaStatusPayload,
  SseTransportMode,
  UiState,
  WorkspaceSummary,
} from "../types";
import cppFixtures from "./fixtures/cpp_host_contracts.json";

describe("C++23 host <-> React UI JSON contracts", () => {
  it("parses and renders all 5 native C++23 svpp.evidence/1 packet shapes without crashing", () => {
    const findX = cppFixtures.find_x_origin as unknown as EvidencePacket;
    const cone = cppFixtures.active_driver_cone as unknown as EvidencePacket;
    const inspect = cppFixtures.inspect_state as unknown as EvidencePacket;
    const waveWin = cppFixtures.query_wave_window as unknown as EvidencePacket;
    const diff = cppFixtures.diff_traces as unknown as EvidencePacket;

    // 1. Flat C++23 find_x_origin (no `.payload` wrapper!)
    expect(findX.schema).toBe("svpp.evidence/1");
    expect(findX.payload).toBeUndefined();
    const xGraph = normalizeConeGraph(findX);
    expect(xGraph.title).toContain(findX.x_origin_signal!);
    expect(xGraph.nodes.length).toBeGreaterThanOrEqual(2);
    expect(xGraph.nodes.some((n) => n.signal === "x_origin_pipe.stage1_q")).toBe(true);
    expect(extractBranchOutcomes(findX).length).toBeGreaterThan(0);
    expect(extractEvidenceMetaLabel(findX)).toContain("find_x_origin");

    const { rerender } = render(<ConeSchematic evidence={findX} onFocusNode={vi.fn()} />);
    expect(screen.getByTestId("cone-schematic")).toHaveTextContent(findX.x_origin_signal!);

    // 2. Flat C++23 active_driver_cone
    expect(cone.payload).toBeUndefined();
    const coneGraph = normalizeConeGraph(cone);
    expect(coneGraph.nodes.length).toBeGreaterThanOrEqual(1);
    expect(extractBranchOutcomes(cone).length).toBeGreaterThanOrEqual(0);
    rerender(<ConeSchematic evidence={cone} onFocusNode={vi.fn()} />);
    expect(screen.getByTestId("cone-schematic")).toHaveTextContent("Driver Cone:");

    // 3. Flat C++23 inspect_state & query_wave_window
    rerender(<ConeSchematic evidence={inspect} onFocusNode={vi.fn()} />);
    expect(screen.getByTestId("cone-schematic")).toHaveTextContent("Active packet: inspect_state");
    rerender(<ConeSchematic evidence={waveWin} onFocusNode={vi.fn()} />);
    expect(screen.getByTestId("cone-schematic")).toHaveTextContent(
      "Active packet: query_wave_window",
    );

    // 4. EvidenceConsole across flat + diff_traces shapes
    const { rerender: rerenderConsole } = render(
      <EvidenceConsole
        evidence={findX}
        consoleEntries={[]}
        simStdout=""
        onRunDiff={vi.fn()}
        onJumpTime={vi.fn()}
      />,
    );
    expect(screen.getByTestId("evidence-summary-banner")).toHaveTextContent(findX.summary ?? "");
    expect(screen.getByTestId("evidence-meta-label")).toHaveTextContent("find_x_origin");

    const normDiff = normalizeDiffTracesPayload(diff);
    expect(normDiff).not.toBeNull();
    expect(normDiff?.equivalent).toBe(false);
    expect(normDiff?.divergences.length).toBeGreaterThan(0);

    rerenderConsole(
      <EvidenceConsole
        evidence={diff}
        consoleEntries={[]}
        simStdout=""
        onRunDiff={vi.fn()}
        onJumpTime={vi.fn()}
      />,
    );
    fireEvent.click(screen.getByRole("button", { name: /Diff Traces/i }));
    expect(screen.getByText("DIVERGED")).toBeInTheDocument();
  });

  it("validates real C++23 WorkspaceSummary, OllamaStatus, and OllamaJob contracts", () => {
    const ws = cppFixtures.workspace_summary as unknown as WorkspaceSummary;
    expect(ws.ui_state.schema).toBe("svpp.ui_state/1");
    expect(ws.scopes.length).toBeGreaterThan(0);
    expect(ws.signal_count).toBeGreaterThan(0);

    const statusOffline = parseOllamaStatus(cppFixtures.ollama_status);
    expect(statusOffline).not.toBeNull();
    expect(statusOffline?.url).toContain("127.0.0.1");

    const statusOnline = parseOllamaStatus(cppFixtures.ollama_status_online);
    expect(statusOnline?.reachable).toBe(true);
    expect(statusOnline?.models).toContain("gemma3:12b");
    expect(statusOnline?.active_model).toBe("qwen2.5-coder:7b");

    const job = parseOllamaJob(cppFixtures.ollama_job);
    expect(job).not.toBeNull();
    expect(job?.status).toBe("idle");
  });

  it("renders conversational vs evidence-backed Ollama replies, health status, and live cancel UX", () => {
    const conv = cppFixtures.ask_ollama_conversational;
    const dbg = cppFixtures.ask_ollama_debug;
    const statusOnline = cppFixtures.ollama_status_online as unknown as OllamaStatusPayload;
    const onCancel = vi.fn();
    const onRefresh = vi.fn();
    const onJump = vi.fn();

    const messages: CopilotMessage[] = [
      {
        id: "m-conv",
        role: "assistant",
        headline: conv.headline,
        detail: conv.detail,
        model: conv.model,
        intent: "conversational",
        usedEvidence: conv.used_evidence,
        citations: conv.citations,
      },
      {
        id: "m-dbg",
        role: "assistant",
        headline: dbg.headline,
        detail: dbg.detail,
        model: dbg.model,
        intent: "x_origin_debug",
        usedEvidence: dbg.used_evidence,
        citations: dbg.citations,
      },
      {
        id: "m-stream",
        jobId: "ai-3",
        role: "assistant",
        headline: "Ollama Answer (x_origin_pipe.data_out)",
        detail: "Stage1 omitted ",
        intent: "x_origin_debug",
        usedEvidence: true,
        streaming: true,
        citations: [],
      },
    ];

    render(
      <ProposalsCopilot
        decisions={[]}
        messages={messages}
        ollamaUrl={statusOnline.url}
        ollamaStatus={statusOnline}
        aiLoading={true}
        aiProgressLabel="Streaming… (15 chars)"
        c1={50}
        onResolveDecision={vi.fn()}
        onDismissDecision={vi.fn()}
        onAskOllama={vi.fn()}
        onDiagnoseOllama={vi.fn()}
        onCancelOllama={onCancel}
        onRefreshOllamaStatus={onRefresh}
        onJumpSource={onJump}
      />,
    );

    // Status pill shows live streaming label & triggers refresh on click.
    const statusBtn = screen.getByTestId("copilot-ollama-status");
    expect(statusBtn).toHaveTextContent("Streaming… (15 chars)");
    fireEvent.click(statusBtn);
    expect(onRefresh).toHaveBeenCalledTimes(1);

    // Cancel button appears while aiLoading and invokes cancellation handler.
    const cancelBtn = screen.getByTestId("ollama-cancel-btn");
    fireEvent.click(cancelBtn);
    expect(onCancel).toHaveBeenCalledTimes(1);

    // Conversational message renders `chat` badge with NO evidence badge/citations,
    // while debug message renders `svpp.evidence/1` badge and clickable citation!
    expect(screen.getByText("chat")).toBeInTheDocument();
    expect(screen.getByText("svpp.evidence/1")).toBeInTheDocument();
    expect(screen.getByTestId("copilot-streaming-pill")).toHaveTextContent("streaming…");

    const citBtn = screen.getByRole("button", { name: dbg.citations[0] });
    fireEvent.click(citBtn);
    expect(onJump).toHaveBeenCalled();
  });

  it("wires /ui/events SSE frames and gracefully falls back to /ui/state polling on disconnect", async () => {
    vi.useFakeTimers();
    try {
      const listeners = new Map<string, ((ev: Event) => void)[]>();
      let esInstance: {
        onopen: (() => void) | null;
        onerror: (() => void) | null;
        close: ReturnType<typeof vi.fn>;
        addEventListener: (type: string, cb: (ev: Event) => void) => void;
      } | null = null;

      class FakeEventSource {
        onopen: (() => void) | null = null;
        onerror: (() => void) | null = null;
        close = vi.fn();
        constructor(public url: string) {
          esInstance = this;
        }
        addEventListener(type: string, cb: (ev: Event) => void) {
          const list = listeners.get(type) ?? [];
          list.push(cb);
          listeners.set(type, list);
        }
      }

      const seenUi: UiState[] = [];
      const seenStatus: OllamaStatusPayload[] = [];
      const seenChunks: OllamaChunkEvent[] = [];
      const seenJobs: OllamaJobStatus[] = [];
      const modes: SseTransportMode[] = [];

      const polledUi: UiState = {
        ...(cppFixtures.ui_state as unknown as UiState),
        revision: 99,
      };
      const fetchMock = vi.fn(async () => ({
        ok: true,
        json: async () => polledUi,
      })) as unknown as typeof fetch;

      const unsub = connectLiveEventStream(
        {
          onUiState: (st) => seenUi.push(st),
          onOllamaStatus: (st) => seenStatus.push(st),
          onOllamaChunk: (ch) => seenChunks.push(ch),
          onOllamaJob: (j) => seenJobs.push(j),
          onTransportChange: (m) => modes.push(m),
        },
        {
          EventSourceCtor: FakeEventSource as unknown as typeof EventSource,
          fetchImpl: fetchMock,
          pollIntervalMs: 250,
        },
      );

      expect(esInstance).not.toBeNull();
      esInstance!.onopen?.();
      expect(modes).toEqual(["sse"]);

      // Deliver genuine C++23 SSE event payloads.
      for (const cb of listeners.get("ui_state") ?? []) {
        cb(new MessageEvent("ui_state", { data: JSON.stringify(cppFixtures.ui_state) }));
      }
      for (const cb of listeners.get("ollama_status") ?? []) {
        cb(
          new MessageEvent("ollama_status", {
            data: JSON.stringify(cppFixtures.ollama_status_online),
          }),
        );
      }
      for (const cb of listeners.get("ollama_chunk") ?? []) {
        cb(
          new MessageEvent("ollama_chunk", {
            data: JSON.stringify({ job_id: "ai-9", delta: "Hello ", accumulated_len: 6 }),
          }),
        );
      }
      for (const cb of listeners.get("ollama_job") ?? []) {
        cb(new MessageEvent("ollama_job", { data: JSON.stringify(cppFixtures.ollama_job) }));
      }

      expect(seenUi).toHaveLength(1);
      expect(seenStatus).toHaveLength(1);
      expect(seenStatus[0].reachable).toBe(true);
      expect(seenChunks).toEqual([{ job_id: "ai-9", delta: "Hello ", accumulated_len: 6 }]);
      expect(seenJobs).toHaveLength(1);

      // Simulate SSE disconnect -> must degrade to polling `/ui/state`.
      esInstance!.onerror?.();
      expect(modes).toEqual(["sse", "polling"]);
      await vi.advanceTimersByTimeAsync(10);
      expect(fetchMock).toHaveBeenCalledWith("/ui/state");
      expect(seenUi.some((s) => s.revision === 99)).toBe(true);

      // Reconnect SSE -> switches back to SSE mode.
      esInstance!.onopen?.();
      expect(modes).toEqual(["sse", "polling", "sse"]);

      unsub();
      expect(esInstance!.close).toHaveBeenCalledTimes(1);
    } finally {
      vi.useRealTimers();
    }
  });

  it("routes invoke, invokeEndpoint, and live events through the MAS in-process WKWebView bridge", async () => {
    const calls: Record<string, unknown>[] = [];
    const w = window as unknown as {
      __SVPP_IN_PROCESS_BRIDGE__?: boolean;
      __svppDispatchEvent?: (eventName: string, rawData: string) => void;
      __svppEventListeners?: Set<unknown>;
      webkit?: {
        messageHandlers?: {
          svppRpc?: { postMessage: (payload: Record<string, unknown>) => Promise<string> };
        };
      };
    };
    const prevBridge = w.__SVPP_IN_PROCESS_BRIDGE__;
    const prevWebkit = w.webkit;
    const prevDispatch = w.__svppDispatchEvent;
    const prevListeners = w.__svppEventListeners;

    try {
      w.__SVPP_IN_PROCESS_BRIDGE__ = true;
      w.webkit = {
        messageHandlers: {
          svppRpc: {
            postMessage: async (payload: Record<string, unknown>) => {
              calls.push(payload);
              if (payload.kind === "endpoint" && payload.endpoint === "/ui/state") {
                return JSON.stringify({ ...cppFixtures.ui_state, revision: 12 });
              }
              return JSON.stringify({ ok: true, method: payload.method ?? payload.endpoint });
            },
          },
        },
      };

      expect(isNativeInProcessBridge()).toBe(true);

      const rpcRes = await invoke<{ ok: boolean; method: string }>("get_workspace_summary", {
        a: 1,
      });
      expect(rpcRes).toEqual({ ok: true, method: "get_workspace_summary" });

      const epRes = await invokeEndpoint<{ ok: boolean; method: string }>("/rpc/coverage");
      expect(epRes).toEqual({ ok: true, method: "/rpc/coverage" });

      const seenUi: UiState[] = [];
      const seenChunks: OllamaChunkEvent[] = [];
      const unsub = connectLiveEventStream({
        onUiState: (s) => seenUi.push(s),
        onOllamaChunk: (c) => seenChunks.push(c),
      });

      await Promise.resolve();
      await Promise.resolve();
      expect(seenUi.some((s) => s.revision === 12)).toBe(true);

      w.__svppDispatchEvent?.(
        "ui_state",
        JSON.stringify({ ...cppFixtures.ui_state, revision: 13 }),
      );
      w.__svppDispatchEvent?.(
        "ollama_chunk",
        JSON.stringify({ job_id: "mas-1", delta: "ok", accumulated_len: 2 }),
      );

      expect(seenUi.some((s) => s.revision === 13)).toBe(true);
      expect(seenChunks).toEqual([{ job_id: "mas-1", delta: "ok", accumulated_len: 2 }]);

      unsub();
      expect(calls.some((c) => c.kind === "rpc" && c.method === "get_workspace_summary")).toBe(
        true,
      );
      expect(calls.some((c) => c.kind === "endpoint" && c.endpoint === "/rpc/coverage")).toBe(true);
    } finally {
      w.__SVPP_IN_PROCESS_BRIDGE__ = prevBridge;
      w.webkit = prevWebkit;
      w.__svppDispatchEvent = prevDispatch;
      w.__svppEventListeners = prevListeners;
    }
  });
});
