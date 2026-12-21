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

/** Callback that unsubscribes an active host event listener or stream. */
export type UnlistenFn = () => void;

/** Event callbacks dispatched by the native C++23 host SSE/bridge transport. */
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

interface NativeRpcMessageHandler {
  postMessage: (payload: Record<string, unknown>) => Promise<string>;
}

type NativeEventListener = (eventName: string, rawData: string) => void;

interface SvppNativeWindow extends Window {
  __SVPP_NATIVE_MACOS__?: boolean;
  __SVPP_IN_PROCESS_BRIDGE__?: boolean;
  __SVPP_AUTH_TOKEN__?: string;
  __svppPendingEvents?: Array<[string, string]>;
  __svppDispatchEvent?: (eventName: string, rawData: string) => void;
  __svppEventListeners?: Set<NativeEventListener>;
  webkit?: {
    messageHandlers?: {
      svppWindow?: unknown;
      svppRpc?: NativeRpcMessageHandler;
    };
  };
}

const getAuthToken = (): string | null => {
  if (typeof window === "undefined") return null;
  const tok = (window as unknown as SvppNativeWindow).__SVPP_AUTH_TOKEN__;
  return typeof tok === "string" && tok.length > 0 ? tok : null;
};

const buildJsonHeaders = (includeJsonContentType: boolean): Record<string, string> | undefined => {
  const tok = getAuthToken();
  const headers: Record<string, string> = {};
  if (includeJsonContentType) {
    headers["Content-Type"] = "application/json";
  }
  if (tok) {
    headers["X-SVPP-Token"] = tok;
  }
  return Object.keys(headers).length > 0 ? headers : undefined;
};

const getNativeRpcHandler = (): NativeRpcMessageHandler | null => {
  if (typeof window === "undefined") return null;
  const w = window as unknown as SvppNativeWindow;
  const h = w.webkit?.messageHandlers?.svppRpc;
  return h && typeof h.postMessage === "function" ? h : null;
};

/**
 * Returns `true` when running inside the sandboxed macOS/desktop in-process
 * `WKScriptMessageHandlerWithReply` (`svppRpc`) or `svpp://` custom scheme bridge.
 */
export const isNativeInProcessBridge = (): boolean => {
  if (typeof window === "undefined") return false;
  const w = window as unknown as SvppNativeWindow;
  if (getNativeRpcHandler() !== null || w.__SVPP_IN_PROCESS_BRIDGE__) {
    return true;
  }
  return window.location.protocol === "svpp:";
};

/**
 * Returns `true` when running against a live native C++23 SV++ host
 * (in-process `WKWebView`/`WebKitGTK` bridge or localhost HTTP loopback).
 */
export const isTauriRuntime = (): boolean =>
  typeof window !== "undefined" &&
  !(import.meta as unknown as { env?: { VITEST?: unknown; MODE?: string } }).env?.VITEST &&
  (import.meta as unknown as { env?: { MODE?: string } }).env?.MODE !== "test" &&
  (isNativeInProcessBridge() ||
    (window.location.protocol === "http:" &&
      (window.location.hostname === "127.0.0.1" || window.location.hostname === "localhost") &&
      window.location.port !== ""));

/** Returns `true` when hosted inside the native macOS Cocoa `WKWebView` shell. */
export const isNativeMacOsRuntime = (): boolean => {
  if (typeof window === "undefined") return false;
  const w = window as unknown as SvppNativeWindow;
  if (w.__SVPP_NATIVE_MACOS__ || w.webkit?.messageHandlers?.svppWindow) {
    return true;
  }
  return (
    typeof document !== "undefined" &&
    document.documentElement?.dataset?.platform === "macos"
  );
};

// The loopback host returns {error} for rejected requests. Keep the offending
// signal or file visible, but never display a proxy's HTML error page.
async function hostError(response: Response, operation: string): Promise<Error> {
  const failure = `SV++ host ${operation} failed (${response.status})`;
  let detail = "";
  try {
    const text = (await response.text()).trim();
    if (text.startsWith("{")) {
      const payload = JSON.parse(text);
      if (typeof payload.error === "string") detail = payload.error.trim();
    } else if (response.headers.get("content-type")?.startsWith("text/plain") && !text.startsWith("<")) {
      detail = text;
    }
  } catch {
    // A malformed or empty body still carries an HTTP status.
  }
  return new Error(detail ? `${failure} · ${detail.slice(0, 1024)}` : failure);
}

/**
 * Invokes a named RPC method on the C++23 host via the in-process bridge or `POST /api/rpc`.
 *
 * @param method - Host RPC method name.
 * @param args - Serializable JSON argument object.
 * @returns Parsed JSON response payload.
 */
export async function invoke<T>(method: string, args: Record<string, unknown> = {}): Promise<T> {
  const nativeRpc = getNativeRpcHandler();
  if (nativeRpc) {
    const raw = await nativeRpc.postMessage({
      kind: "rpc",
      method,
      argsJson: JSON.stringify(args),
    });
    return JSON.parse(raw) as T;
  }
  if (isNativeInProcessBridge()) {
    throw new Error(`SV++ in-process bridge unavailable for RPC '${method}'`);
  }
  const resp = await fetch("/api/rpc", {
    method: "POST",
    headers: buildJsonHeaders(true),
    body: JSON.stringify({ method, args }),
  });
  if (!resp.ok) {
    throw await hostError(resp, `RPC '${method}'`);
  }
  return (await resp.json()) as T;
}

/**
 * Calls a host REST/RPC endpoint path directly via the in-process bridge or HTTP `GET`/`POST`.
 *
 * @param endpoint - Host endpoint path (e.g. `"/rpc/coverage"`).
 * @param body - Optional JSON request body (`POST` when provided, `GET` otherwise).
 * @returns Parsed JSON response payload.
 */
export async function invokeEndpoint<T>(
  endpoint: string,
  body?: Record<string, unknown>,
): Promise<T> {
  const nativeRpc = getNativeRpcHandler();
  if (nativeRpc) {
    const raw = await nativeRpc.postMessage({
      kind: "endpoint",
      endpoint,
      bodyJson: body ? JSON.stringify(body) : "",
    });
    return JSON.parse(raw) as T;
  }
  if (isNativeInProcessBridge()) {
    throw new Error(`SV++ in-process bridge unavailable for endpoint '${endpoint}'`);
  }
  const resp = await fetch(endpoint, {
    method: body ? "POST" : "GET",
    headers: buildJsonHeaders(Boolean(body)),
    body: body ? JSON.stringify(body) : undefined,
  });
  if (!resp.ok) {
    throw await hostError(resp, `endpoint '${endpoint}'`);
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
      const authHeaders = buildJsonHeaders(false);
      const resp = authHeaders ? await fetchFn(stateUrl, { headers: authHeaders }) : await fetchFn(stateUrl);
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

  const dispatchEventFrame = (eventName: string, raw: string) => {
    if (closed || typeof raw !== "string") return;
    try {
      switch (eventName) {
        case "ui_state":
          emitUiState(JSON.parse(raw) as UiState);
          break;
        case "layout_loaded":
          if (raw.trim().startsWith("{")) {
            handlers.onLayoutLoaded?.(raw);
          }
          break;
        case "wave_diagram_patch": {
          const parsed = JSON.parse(raw) as WaveDiagramPatch;
          if (parsed && typeof parsed === "object") {
            handlers.onWaveDiagramPatch?.(parsed);
          }
          break;
        }
        case "wcp_signal_color": {
          const parsed = JSON.parse(raw) as WcpSignalColorEvent;
          if (parsed && typeof parsed.signal === "string" && typeof parsed.color === "string") {
            handlers.onWcpSignalColor?.(parsed);
          }
          break;
        }
        case "ollama_status": {
          const parsed = parseOllamaStatus(JSON.parse(raw));
          if (parsed) handlers.onOllamaStatus?.(parsed);
          break;
        }
        case "ollama_chunk": {
          const parsed = JSON.parse(raw) as OllamaChunkEvent;
          if (parsed && typeof parsed.delta === "string") {
            handlers.onOllamaChunk?.(parsed);
          }
          break;
        }
        case "ollama_job": {
          const parsed = parseOllamaJob(JSON.parse(raw));
          if (parsed) handlers.onOllamaJob?.(parsed);
          break;
        }
        case "copilot_tool_start": {
          const parsed = JSON.parse(raw) as CopilotToolStartEvent;
          if (parsed && typeof parsed.tool === "string") {
            handlers.onCopilotToolStart?.(parsed);
          }
          break;
        }
        case "copilot_tool_done": {
          const parsed = JSON.parse(raw) as CopilotToolDoneEvent;
          if (parsed && typeof parsed.tool === "string") {
            handlers.onCopilotToolDone?.(parsed);
          }
          break;
        }
        case "copilot_token": {
          const parsed = JSON.parse(raw) as CopilotTokenEvent;
          if (parsed && typeof parsed.delta === "string") {
            handlers.onCopilotToken?.(parsed);
          }
          break;
        }
        case "copilot_done": {
          const parsed = parseOllamaJob(JSON.parse(raw));
          if (parsed) handlers.onCopilotDone?.(parsed);
          break;
        }
        case "copilot_error": {
          const parsed = JSON.parse(raw) as CopilotErrorEvent;
          if (parsed && typeof parsed.error === "string") {
            handlers.onCopilotError?.(parsed);
          }
          break;
        }
        default:
          break;
      }
    } catch {
      // Ignore malformed frame.
    }
  };

  if (!options?.EventSourceCtor && isNativeInProcessBridge()) {
    const w = window as unknown as SvppNativeWindow;
    if (!w.__svppEventListeners) {
      w.__svppEventListeners = new Set<NativeEventListener>();
    }
    w.__svppDispatchEvent = (eventName: string, rawData: string) => {
      for (const fn of w.__svppEventListeners ?? []) {
        fn(eventName, rawData);
      }
    };
    const listener: NativeEventListener = (eventName, rawData) => {
      dispatchEventFrame(eventName, rawData);
    };
    w.__svppEventListeners.add(listener);
    if (Array.isArray(w.__svppPendingEvents) && w.__svppPendingEvents.length > 0) {
      const queued = w.__svppPendingEvents.splice(0, w.__svppPendingEvents.length);
      for (const [evName, evData] of queued) {
        dispatchEventFrame(evName, evData);
      }
    }
    handlers.onTransportChange?.("sse");
    void invokeEndpoint<UiState>(stateUrl)
      .then((st) => {
        if (!closed) emitUiState(st);
      })
      .catch(() => {
        // Ignore transient startup errors.
      });
    return () => {
      closed = true;
      w.__svppEventListeners?.delete(listener);
    };
  }

  if (ESCtor) {
    try {
      const tok = getAuthToken();
      const sseTarget = tok
        ? `${eventsUrl}${eventsUrl.includes("?") ? "&" : "?"}token=${encodeURIComponent(tok)}`
        : eventsUrl;
      es = new ESCtor(sseTarget);
      es.onopen = () => {
        if (closed) return;
        stopPolling();
        handlers.onTransportChange?.("sse");
      };
      for (const eventName of [
        "ui_state",
        "layout_loaded",
        "wave_diagram_patch",
        "wcp_signal_color",
        "ollama_status",
        "ollama_chunk",
        "ollama_job",
        "copilot_tool_start",
        "copilot_tool_done",
        "copilot_token",
        "copilot_done",
        "copilot_error",
      ]) {
        es.addEventListener(eventName, (ev: Event) => {
          const raw = (ev as MessageEvent).data;
          if (typeof raw === "string") {
            dispatchEventFrame(eventName, raw);
          }
        });
      }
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
