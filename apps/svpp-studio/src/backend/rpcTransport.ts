// Zero-Rust C++23 `svpp-studio` Host HTTP/RPC + SSE Transport (`POST /api/rpc`,
// `GET /ui/state`, `GET /ui/events` with automatic polling fallback).

import { parseOllamaJob, parseOllamaStatus } from "../contracts/evidenceContract";
import type {
  CopilotErrorEvent,
  CopilotTokenEvent,
  CopilotToolDoneEvent,
  CopilotToolStartEvent,
  OllamaChunkEvent,
  OllamaJobStatus,
  OllamaStatusPayload,
  SseTransportMode,
  UiState,
  WaveDiagramPatch,
  WcpSignalColorEvent,
} from "../types";

export type UnlistenFn = () => void;

export interface StudioEventHandlers {
  onUiState?: (state: UiState) => void;
  onLayoutLoaded?: (rawJson: string) => void;
  onWaveDiagramPatch?: (patch: WaveDiagramPatch) => void;
  onWcpSignalColor?: (ev: WcpSignalColorEvent) => void;
  onOllamaStatus?: (status: OllamaStatusPayload) => void;
  onOllamaChunk?: (chunk: OllamaChunkEvent) => void;
  onOllamaJob?: (job: OllamaJobStatus) => void;
  onCopilotToolStart?: (ev: CopilotToolStartEvent) => void;
  onCopilotToolDone?: (ev: CopilotToolDoneEvent) => void;
  onCopilotToken?: (ev: CopilotTokenEvent) => void;
  onCopilotDone?: (job: OllamaJobStatus) => void;
  onCopilotError?: (ev: CopilotErrorEvent) => void;
  onTransportChange?: (mode: SseTransportMode) => void;
}

export const isTauriRuntime = (): boolean =>
  typeof window !== "undefined" &&
  !(import.meta as unknown as { env?: { VITEST?: unknown; MODE?: string } }).env?.VITEST &&
  (import.meta as unknown as { env?: { MODE?: string } }).env?.MODE !== "test" &&
  window.location.protocol === "http:" &&
  (window.location.hostname === "127.0.0.1" || window.location.hostname === "localhost") &&
  window.location.port !== "";

export const isNativeMacOsRuntime = (): boolean => {
  if (typeof window === "undefined") return false;
  const w = window as unknown as {
    __SVPP_NATIVE_MACOS__?: boolean;
    webkit?: { messageHandlers?: { svppWindow?: unknown } };
  };
  if (w.__SVPP_NATIVE_MACOS__ || w.webkit?.messageHandlers?.svppWindow) {
    return true;
  }
  return (
    typeof document !== "undefined" &&
    document.documentElement?.dataset?.platform === "macos"
  );
};

export async function invoke<T>(method: string, args: Record<string, unknown> = {}): Promise<T> {
  const resp = await fetch("/api/rpc", {
    method: "POST",
    headers: { "Content-Type": "application/json" },
    body: JSON.stringify({ method, args }),
  });
  if (!resp.ok) {
    throw new Error(`SV++ host RPC '${method}' failed (${resp.status})`);
  }
  return (await resp.json()) as T;
}

export async function invokeEndpoint<T>(
  endpoint: string,
  body?: Record<string, unknown>,
): Promise<T> {
  const resp = await fetch(endpoint, {
    method: body ? "POST" : "GET",
    headers: body ? { "Content-Type": "application/json" } : undefined,
    body: body ? JSON.stringify(body) : undefined,
  });
  if (!resp.ok) {
    throw new Error(`SV++ host endpoint '${endpoint}' failed (${resp.status})`);
  }
  return (await resp.json()) as T;
}

/**
 * Connects to the C++23 host `/ui/events` SSE stream with automatic fallback to
 * `/ui/state` polling when EventSource is unavailable or disconnects.
 */
export function connectLiveEventStream(
  handlers: StudioEventHandlers,
  options?: {
    eventsUrl?: string;
    stateUrl?: string;
    pollIntervalMs?: number;
    EventSourceCtor?: typeof EventSource;
    fetchImpl?: typeof fetch;
  },
): UnlistenFn {
  const eventsUrl = options?.eventsUrl ?? "/ui/events";
  const stateUrl = options?.stateUrl ?? "/ui/state";
  const pollIntervalMs = options?.pollIntervalMs ?? 500;
  const ESCtor =
    options?.EventSourceCtor ?? (typeof EventSource !== "undefined" ? EventSource : undefined);
  const fetchFn = options?.fetchImpl ?? fetch;

  let closed = false;
  let lastRev = -1;
  let pollTimer: ReturnType<typeof setInterval> | null = null;
  let es: EventSource | null = null;

  const emitUiState = (st: UiState) => {
    if (st && typeof st.revision === "number" && st.revision !== lastRev) {
      lastRev = st.revision;
      handlers.onUiState?.(st);
    }
  };

  const pollOnce = async () => {
    if (closed) return;
    try {
      const resp = await fetchFn(stateUrl);
      if (!resp.ok || closed) return;
      const st = (await resp.json()) as UiState;
      emitUiState(st);
    } catch {
      // Ignore transient poll errors while host restarts or shuts down.
    }
  };

  const startPolling = () => {
    if (closed || pollTimer !== null) return;
    handlers.onTransportChange?.("polling");
    void pollOnce();
    pollTimer = setInterval(() => {
      void pollOnce();
    }, pollIntervalMs);
  };

  const stopPolling = () => {
    if (pollTimer !== null) {
      clearInterval(pollTimer);
      pollTimer = null;
    }
  };

  if (ESCtor) {
    try {
      es = new ESCtor(eventsUrl);
      es.onopen = () => {
        if (closed) return;
        stopPolling();
        handlers.onTransportChange?.("sse");
      };
      es.addEventListener("ui_state", (ev: Event) => {
        if (closed) return;
        const raw = (ev as MessageEvent).data;
        if (typeof raw !== "string") return;
        try {
          emitUiState(JSON.parse(raw) as UiState);
        } catch {
          // Ignore malformed frame.
        }
      });
      es.addEventListener("layout_loaded", (ev: Event) => {
        if (closed) return;
        const raw = (ev as MessageEvent).data;
        if (typeof raw === "string" && raw.trim().startsWith("{")) {
          handlers.onLayoutLoaded?.(raw);
        }
      });
      es.addEventListener("wave_diagram_patch", (ev: Event) => {
        if (closed) return;
        const raw = (ev as MessageEvent).data;
        if (typeof raw !== "string") return;
        try {
          const parsed = JSON.parse(raw) as WaveDiagramPatch;
          if (parsed && typeof parsed === "object") {
            handlers.onWaveDiagramPatch?.(parsed);
          }
        } catch {
          // Ignore malformed frame.
        }
      });
      es.addEventListener("wcp_signal_color", (ev: Event) => {
        if (closed) return;
        const raw = (ev as MessageEvent).data;
        if (typeof raw !== "string") return;
        try {
          const parsed = JSON.parse(raw) as WcpSignalColorEvent;
          if (parsed && typeof parsed.signal === "string" && typeof parsed.color === "string") {
            handlers.onWcpSignalColor?.(parsed);
          }
        } catch {
          // Ignore malformed frame.
        }
      });
      es.addEventListener("ollama_status", (ev: Event) => {
        if (closed) return;
        const raw = (ev as MessageEvent).data;
        if (typeof raw !== "string") return;
        try {
          const parsed = parseOllamaStatus(JSON.parse(raw));
          if (parsed) handlers.onOllamaStatus?.(parsed);
        } catch {
          // Ignore malformed frame.
        }
      });
      es.addEventListener("ollama_chunk", (ev: Event) => {
        if (closed) return;
        const raw = (ev as MessageEvent).data;
        if (typeof raw !== "string") return;
        try {
          const parsed = JSON.parse(raw) as OllamaChunkEvent;
          if (parsed && typeof parsed.delta === "string") {
            handlers.onOllamaChunk?.(parsed);
          }
        } catch {
          // Ignore malformed frame.
        }
      });
      es.addEventListener("ollama_job", (ev: Event) => {
        if (closed) return;
        const raw = (ev as MessageEvent).data;
        if (typeof raw !== "string") return;
        try {
          const parsed = parseOllamaJob(JSON.parse(raw));
          if (parsed) handlers.onOllamaJob?.(parsed);
        } catch {
          // Ignore malformed frame.
        }
      });
      es.addEventListener("copilot_tool_start", (ev: Event) => {
        if (closed) return;
        const raw = (ev as MessageEvent).data;
        if (typeof raw !== "string") return;
        try {
          const parsed = JSON.parse(raw) as CopilotToolStartEvent;
          if (parsed && typeof parsed.tool === "string") {
            handlers.onCopilotToolStart?.(parsed);
          }
        } catch {
          // Ignore malformed frame.
        }
      });
      es.addEventListener("copilot_tool_done", (ev: Event) => {
        if (closed) return;
        const raw = (ev as MessageEvent).data;
        if (typeof raw !== "string") return;
        try {
          const parsed = JSON.parse(raw) as CopilotToolDoneEvent;
          if (parsed && typeof parsed.tool === "string") {
            handlers.onCopilotToolDone?.(parsed);
          }
        } catch {
          // Ignore malformed frame.
        }
      });
      es.addEventListener("copilot_token", (ev: Event) => {
        if (closed) return;
        const raw = (ev as MessageEvent).data;
        if (typeof raw !== "string") return;
        try {
          const parsed = JSON.parse(raw) as CopilotTokenEvent;
          if (parsed && typeof parsed.delta === "string") {
            handlers.onCopilotToken?.(parsed);
          }
        } catch {
          // Ignore malformed frame.
        }
      });
      es.addEventListener("copilot_done", (ev: Event) => {
        if (closed) return;
        const raw = (ev as MessageEvent).data;
        if (typeof raw !== "string") return;
        try {
          const parsed = parseOllamaJob(JSON.parse(raw));
          if (parsed) handlers.onCopilotDone?.(parsed);
        } catch {
          // Ignore malformed frame.
        }
      });
      es.addEventListener("copilot_error", (ev: Event) => {
        if (closed) return;
        const raw = (ev as MessageEvent).data;
        if (typeof raw !== "string") return;
        try {
          const parsed = JSON.parse(raw) as CopilotErrorEvent;
          if (parsed && typeof parsed.error === "string") {
            handlers.onCopilotError?.(parsed);
          }
        } catch {
          // Ignore malformed frame.
        }
      });
      es.onerror = () => {
        if (closed) return;
        startPolling();
      };
    } catch {
      startPolling();
    }
  } else {
    startPolling();
  }

  return () => {
    closed = true;
    stopPolling();
    es?.close();
    es = null;
  };
}
