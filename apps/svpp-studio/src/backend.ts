/**
 * Unified SV++ backend facade and live RPC client.
 *
 * Routes requests across three execution environments:
 * 1. Native C++23 host (`WKWebView` on macOS, `WebKitGTK` on Linux, or `--web`)
 *    via in-process `svppRpc` bridge or loopback `POST /api/rpc` + SSE `/ui/events`.
 * 2. SEP-1865 MCP App iframe via `mcpBridge`.
 * 3. Stateful deterministic browser-preview / Vitest fallback (`mockBackend`).
 */

import { isMcpAppSurface, mcpBridge } from "./mcpApp";
import { applyMockUiCommand, mockBackend, resetMockBackend } from "./backend/mockBackend";
import {
  connectLiveEventStream,
  invoke,
  invokeEndpoint,
  isNativeInProcessBridge,
  isNativeMacOsRuntime,
  isTauriRuntime,
  type StudioEventHandlers,
  type UnlistenFn,
} from "./backend/rpcTransport";
import type {
  ActiveLoadsPayload,
  AssertionsReportPayload,
  BreakpointKind,
  BreakpointsResponse,
  CancelOllamaJobResponse,
  CodeTraceAction,
  CodeTraceResult,
  CopilotCompactResult,
  CopilotMode,
  CopilotSettings,
  CopilotThreadDetailPayload,
  CopilotThreadListPayload,
  CoverageReportPayload,
  DeltaCyclesPayload,
  DemoKey,
  DiagnosticsReportPayload,
  DiffOverlayPayload,
  EvidencePacket,
  ForceActionResponse,
  OllamaJobStatus,
  OllamaResponsePayload,
  OllamaStatusPayload,
  PowerReportPayload,
  RewindResponse,
  SimControlAction,
  SourceFilePayload,
  SourceOutlinePayload,
  StartOllamaJobRequest,
  UiState,
  UvmReportPayload,
  VerifyPatchReceipt,
  WaveDiagramPatch,
  WaveformWindowPayload,
  WhatIfForceInput,
  WhatIfResponse,
  WorkspaceSummary,
} from "./types";

export {
  connectLiveEventStream,
  isNativeInProcessBridge,
  isNativeMacOsRuntime,
  isTauriRuntime,
  resetMockBackend,
  type StudioEventHandlers,
  type UnlistenFn,
};

/**
 * Primary RPC client used by the SV++ workbench store and components.
 *
 * Every method transparently dispatches to the live C++23 host when running in
 * native or `--web` mode, and falls back to {@link mockBackend} in browser
 * previews and Vitest suites.
 */
export const backend = {
  /** Fetches the active workspace summary, scopes, UI state, and host status. */
  async getWorkspaceSummary(): Promise<WorkspaceSummary> {
    if (isTauriRuntime()) {
      return invoke<WorkspaceSummary>("get_workspace_summary");
    }
    return mockBackend.getWorkspaceSummary();
  },

  /** Loads and simulates one of the bundled runnable SystemVerilog demos. */
  async loadDemo(demo: DemoKey): Promise<WorkspaceSummary> {
    if (isTauriRuntime()) {
      return invoke<WorkspaceSummary>("load_demo", { demo });
    }
    return mockBackend.loadDemo(demo);
  },

  /** Loads a `.sv`/`.v` design or `.vcd`/`.fst` waveform from disk. */
  async loadFile(path: string, maxTime?: number): Promise<WorkspaceSummary> {
    if (isTauriRuntime()) {
      return invoke<WorkspaceSummary>("load_file", { path, maxTime });
    }
    return mockBackend.loadFile(path, maxTime);
  },

  /** Opens a native OS file picker dialog (`NSOpenPanel` / GTK chooser). */
  async pickNativeFile(): Promise<string | null> {
    if (isTauriRuntime()) {
      return invoke<string | null>("pick_native_file");
    }
    return null;
  },

  /** Opens a native OS folder picker dialog for multi-file RTL projects. */
  async pickNativeFolder(): Promise<string | null> {
    if (isTauriRuntime()) {
      return invoke<string | null>("pick_folder");
    }
    return null;
  },

  /** Compiles and simulates a directory of SystemVerilog sources. */
  async openFolder(path: string, maxTime?: number): Promise<WorkspaceSummary> {
    if (isTauriRuntime()) {
      return invoke<WorkspaceSummary>("open_folder", { path, maxTime });
    }
    return mockBackend.openFolder(path, maxTime);
  },

  /** Opens a native OS save dialog and returns the selected destination path. */
  async saveFileDialog(opts?: {
    title?: string;
    defaultName?: string;
    extensions?: string[];
    kind?: "layout" | "ucis" | "vcd" | "fst";
  }): Promise<string | null> {
    if (isTauriRuntime()) {
      return invoke<string | null>("save_file_dialog", {
        title: opts?.title ?? null,
        defaultName: opts?.defaultName ?? null,
        extensions: opts?.extensions ?? null,
        kind: opts?.kind ?? "layout",
      });
    }
    return null;
  },

  /** Writes UTF-8 text via a native sandbox-safe save panel (`NSSavePanel` / GTK). */
  async saveTextFile(opts: {
    title?: string;
    defaultName?: string;
    extensions?: string[];
    content: string;
    path?: string | null;
  }): Promise<{ saved: boolean; cancelled?: boolean; path: string | null; bytes?: number }> {
    if (isTauriRuntime()) {
      return invoke<{ saved: boolean; cancelled?: boolean; path: string | null; bytes?: number }>(
        "save_text_file",
        {
          ...(opts.title ? { title: opts.title } : {}),
          ...(opts.defaultName ? { defaultName: opts.defaultName } : {}),
          ...(opts.extensions ? { extensions: opts.extensions } : {}),
          ...(opts.path ? { path: opts.path } : {}),
          content: opts.content,
        },
      );
    }
    return { saved: false, cancelled: true, path: null };
  },

  /** Saves a `.svppw` waveform layout via the native save dialog. */
  async saveLayoutAs(opts?: {
    path?: string | null;
    content?: string;
    layout?: Record<string, unknown>;
    defaultName?: string;
  }): Promise<{ saved: boolean; cancelled?: boolean; path: string | null; bytes?: number }> {
    if (isTauriRuntime()) {
      return invoke<{ saved: boolean; cancelled?: boolean; path: string | null; bytes?: number }>(
        "save_layout_as",
        {
          path: opts?.path ?? null,
          content: opts?.content ?? null,
          layout: opts?.layout ?? null,
          defaultName: opts?.defaultName ?? "waveform.svppw",
        },
      );
    }
    return { saved: false, cancelled: true, path: null };
  },

  /** Exports UCIS XML coverage through the native host save dialog. */
  async exportUcis(
    path?: string | null,
  ): Promise<{ saved: boolean; cancelled?: boolean; path: string | null; format?: string }> {
    if (isTauriRuntime()) {
      return invoke<{ saved: boolean; cancelled?: boolean; path: string | null; format?: string }>(
        "export_ucis",
        { path: path ?? null },
      );
    }
    return { saved: false, cancelled: true, path: null };
  },

  /** Exports the active waveform database to `.vcd` or `.fst` via the native host. */
  async exportWaveform(opts?: {
    path?: string | null;
    format?: "vcd" | "fst";
  }): Promise<{ saved: boolean; cancelled?: boolean; path: string | null; format?: string }> {
    if (isTauriRuntime()) {
      return invoke<{ saved: boolean; cancelled?: boolean; path: string | null; format?: string }>(
        "export_waveform",
        { path: opts?.path ?? null, format: opts?.format ?? "" },
      );
    }
    return { saved: false, cancelled: true, path: null };
  },

  /** Reads the latest synchronized {@link UiState} from the host. */
  async getUiState(): Promise<UiState> {
    if (isTauriRuntime()) {
      return invoke<UiState>("get_ui_state");
    }
    return mockBackend.getUiState();
  },

  /** Applies an atomic UI control mutation (viewport, watched signals, annotations, decisions). */
  async applyUiCommand(command: Record<string, unknown>): Promise<UiState> {
    if (isTauriRuntime()) {
      return invoke<UiState>("apply_ui_command", { command });
    }
    if (isMcpAppSurface) {
      try {
        return await mcpBridge.callTool<UiState>("ui_control", command);
      } catch {
        // Fallback to local state when host does not expose ui_control.
      }
    }
    return applyMockUiCommand(command);
  },

  /** Retrieves a preloaded `.svppw` layout JSON string supplied on CLI launch, if any. */
  async getLoadedLayout(): Promise<string | null> {
    if (isTauriRuntime()) {
      const raw = await invoke<unknown>("get_loaded_layout", {});
      if (!raw) return null;
      return typeof raw === "string" ? raw : JSON.stringify(raw);
    }
    return null;
  },

  /** Pushes a timing diagram overlay patch to the host. */
  async applyWaveDiagram(patch: WaveDiagramPatch): Promise<WaveDiagramPatch> {
    if (isTauriRuntime()) {
      return invoke<WaveDiagramPatch>("apply_wave_diagram", { patch });
    }
    return patch;
  },

  /** Fetches any active host-provided timing diagram overlay patch. */
  async getWaveDiagram(): Promise<WaveDiagramPatch | null> {
    if (isTauriRuntime()) {
      const raw = await invoke<WaveDiagramPatch | null>("get_wave_diagram", {});
      return raw && typeof raw === "object" ? raw : null;
    }
    return null;
  },

  /** Queries waveform segments for watched (or specified) signals over a time window. */
  async getWaveformWindow(
    signals?: string[],
    tStart?: number,
    tEnd?: number,
  ): Promise<WaveformWindowPayload> {
    if (isTauriRuntime()) {
      return invoke<WaveformWindowPayload>("get_waveform_window", {
        signals: signals ?? null,
        tStart: tStart ?? null,
        tEnd: tEnd ?? null,
      });
    }
    return mockBackend.getWaveformWindow();
  },

  /** Queries zero-time delta-cycle transitions at the given simulation time. */
  async getDeltaCycles(time?: number, signals?: string[]): Promise<DeltaCyclesPayload> {
    if (isTauriRuntime()) {
      return invoke<DeltaCyclesPayload>("get_delta_cycles", {
        time: time ?? null,
        signals: signals ?? null,
      });
    }
    return mockBackend.getDeltaCycles(time, signals);
  },

  /** Runs Seam 1 (`inspect_state`) evidence query at `time`. */
  async runInspectState(
    query: string,
    time: number,
    maxSignals = 64,
    syncUi = true,
  ): Promise<EvidencePacket> {
    if (isTauriRuntime()) {
      return invoke<EvidencePacket>("run_inspect_state", {
        query,
        time,
        maxSignals,
        syncUi,
      });
    }
    return mockBackend.runInspectState(query, time);
  },

  /** Runs Seam 2 (`active_driver_cone`) causal backward slice for `signal` at `time`. */
  async runActiveDriverCone(
    signal: string,
    time: number,
    maxDepth = 6,
    syncUi = true,
  ): Promise<EvidencePacket> {
    if (isTauriRuntime()) {
      return invoke<EvidencePacket>("run_active_driver_cone", {
        signal,
        time,
        maxDepth,
        syncUi,
      });
    }
    return mockBackend.runActiveDriverCone(signal, time, maxDepth);
  },

  /** Runs Seam 3 (`find_x_origin`) to trace the earliest X introduction for `signal`. */
  async runFindXOrigin(signal: string, time: number, syncUi = true): Promise<EvidencePacket> {
    if (isTauriRuntime()) {
      return invoke<EvidencePacket>("run_find_x_origin", { signal, time, syncUi });
    }
    return mockBackend.runFindXOrigin();
  },

  /** Runs Seam 4 (`query_wave_window`) bounded evidence window query. */
  async runWaveWindow(
    signals: string[],
    tStart: number,
    tEnd: number,
    syncUi = false,
  ): Promise<EvidencePacket> {
    if (isTauriRuntime()) {
      return invoke<EvidencePacket>("run_wave_window", {
        signals,
        tStart,
        tEnd,
        syncUi,
      });
    }
    return mockBackend.runWaveWindow(signals, tStart, tEnd);
  },

  /** Runs Seam 5 (`diff_traces`) golden-vs-DUT trace comparison. */
  async runDiffTraces(
    refPath: string,
    dutPath?: string,
    maxTime?: number,
    clockSignal?: string,
    syncUi = true,
  ): Promise<EvidencePacket> {
    if (isTauriRuntime()) {
      return invoke<EvidencePacket>("run_diff_traces", {
        refPath,
        dutPath: dutPath ?? null,
        maxTime: maxTime ?? null,
        clockSignal: clockSignal ?? null,
        syncUi,
      });
    }
    return mockBackend.runDiffTraces();
  },

  /** Executes a live simulator control command (`reset`, `step_delta`, `step_time`, `run_ticks`, `run_to_end`, `stop`). */
  async simControl(action: SimControlAction, ticks?: number): Promise<WorkspaceSummary> {
    if (isTauriRuntime()) {
      return invoke<WorkspaceSummary>("sim_control", {
        action,
        ticks: ticks ?? null,
      });
    }
    return mockBackend.simControl(action, ticks);
  },

  /** Runs a zero-side-effect counterfactual What-If force probe with automatic rollback. */
  async runWhatIf(
    forces: WhatIfForceInput[],
    ticks = 20,
    atTime?: number,
  ): Promise<WhatIfResponse> {
    if (isTauriRuntime()) {
      return invoke<WhatIfResponse>("run_what_if", {
        forces,
        ticks,
        atTime: atTime ?? null,
      });
    }
    return mockBackend.runWhatIf(forces, ticks, atTime);
  },

  /** Loads the full text of a workspace SystemVerilog source file. */
  async getSourceFile(path: string): Promise<SourceFilePayload> {
    if (isTauriRuntime()) {
      return invoke<SourceFilePayload>("get_source_file", { path });
    }
    return mockBackend.getSourceFile(path);
  },

  /** Checks local loopback Ollama health and installed model metadata. */
  async checkOllamaStatus(refresh = true): Promise<OllamaStatusPayload> {
    if (isTauriRuntime()) {
      return invoke<OllamaStatusPayload>("check_ollama_status", { refresh });
    }
    return mockBackend.checkOllamaStatus();
  },

  /** Lists installed local Ollama models (refreshes cached status when `refresh` is true). */
  async listOllamaModels(refresh = true): Promise<OllamaStatusPayload> {
    if (isTauriRuntime()) {
      return invoke<OllamaStatusPayload>("list_ollama_models", { refresh });
    }
    return this.checkOllamaStatus(refresh);
  },

  /** Selects the active local Ollama model for `svAgent` requests. */
  async setOllamaModel(model: string | null): Promise<OllamaStatusPayload> {
    if (isTauriRuntime()) {
      return invoke<OllamaStatusPayload>("set_ollama_model", { model: model ?? "" });
    }
    return mockBackend.setOllamaModel(model);
  },

  /** Reads current `svAgent` settings (mode, keep-alive, custom instructions, model). */
  async getCopilotSettings(): Promise<CopilotSettings> {
    if (isTauriRuntime()) {
      return invoke<CopilotSettings>("get_copilot_settings");
    }
    return mockBackend.getCopilotSettings();
  },

  /** Updates `svAgent` settings on the host. */
  async setCopilotSettings(partial: Partial<CopilotSettings>): Promise<CopilotSettings> {
    if (isTauriRuntime()) {
      return invoke<CopilotSettings>("set_copilot_settings", partial as Record<string, unknown>);
    }
    return mockBackend.setCopilotSettings(partial);
  },

  /** Lists all `svAgent` conversation threads and the active thread ID. */
  async listThreads(): Promise<CopilotThreadListPayload> {
    if (isTauriRuntime()) {
      return invoke<CopilotThreadListPayload>("list_threads");
    }
    return mockBackend.listThreads();
  },

  /** Creates and activates a new `svAgent` conversation thread. */
  async newThread(title?: string): Promise<CopilotThreadDetailPayload> {
    if (isTauriRuntime()) {
      return invoke<CopilotThreadDetailPayload>("new_thread", { title: title ?? "" });
    }
    return mockBackend.newThread(title);
  },

  /** Switches the active `svAgent` conversation thread by ID. */
  async switchThread(threadId: string): Promise<CopilotThreadDetailPayload> {
    if (isTauriRuntime()) {
      return invoke<CopilotThreadDetailPayload>("switch_thread", { thread_id: threadId });
    }
    return mockBackend.switchThread(threadId);
  },

  /** Clears all messages in the specified (or active) `svAgent` thread. */
  async clearThread(threadId?: string): Promise<CopilotThreadDetailPayload> {
    if (isTauriRuntime()) {
      return invoke<CopilotThreadDetailPayload>("clear_thread", { thread_id: threadId ?? "" });
    }
    return mockBackend.clearThread(threadId);
  },

  /** Compacts the specified (or active) `svAgent` thread into a pinned summary block. */
  async compactThread(threadId?: string, model?: string | null): Promise<CopilotCompactResult> {
    if (isTauriRuntime()) {
      return invoke<CopilotCompactResult>("compact_thread", {
        thread_id: threadId ?? "",
        model: model ?? null,
      });
    }
    return mockBackend.compactThread(threadId);
  },

  /** Starts an asynchronous streaming Ollama job (`ask` or `diagnose`). */
  async startOllamaJob(req: StartOllamaJobRequest): Promise<OllamaJobStatus> {
    if (isTauriRuntime()) {
      return invoke<OllamaJobStatus>("start_ollama_job", {
        mode: req.mode,
        copilotMode: req.copilotMode ?? null,
        model: req.model ?? null,
        threadId: req.threadId ?? null,
        question: req.question ?? "",
        signal: req.signal ?? null,
        time: req.time ?? null,
        mentions: req.mentions ?? [],
        includeEvidence: req.includeEvidence ?? false,
      });
    }
    return mockBackend.startOllamaJob(req);
  },

  /** Cancels a running Ollama job by ID (or the currently active job). */
  async cancelOllamaJob(jobId?: string): Promise<CancelOllamaJobResponse> {
    if (isTauriRuntime()) {
      return invoke<CancelOllamaJobResponse>("cancel_ollama_job", { job_id: jobId ?? null });
    }
    return mockBackend.cancelOllamaJob(jobId);
  },

  /** Polls the latest status of an asynchronous Ollama job. */
  async getOllamaJob(jobId?: string): Promise<OllamaJobStatus> {
    if (isTauriRuntime()) {
      return invoke<OllamaJobStatus>("get_ollama_job", { job_id: jobId ?? null });
    }
    return mockBackend.getOllamaJob();
  },

  /** Sends a synchronous `ask` prompt to Ollama (used outside streaming native jobs). */
  async askOllama(
    question: string,
    opts?: {
      model?: string | null;
      copilotMode?: CopilotMode;
      threadId?: string | null;
      mentions?: string[];
    },
  ): Promise<OllamaResponsePayload> {
    if (isTauriRuntime()) {
      return invoke<OllamaResponsePayload>("ask_ollama", {
        question,
        model: opts?.model ?? null,
        copilotMode: opts?.copilotMode ?? null,
        threadId: opts?.threadId ?? null,
        mentions: opts?.mentions ?? [],
      });
    }
    return mockBackend.askOllama(question, opts);
  },

  /** Requests an evidence-backed diagnosis from Ollama at the given signal/time. */
  async diagnoseOllama(signal?: string, time?: number): Promise<OllamaResponsePayload> {
    if (isTauriRuntime()) {
      return invoke<OllamaResponsePayload>("diagnose_ollama", {
        signal: signal ?? null,
        time: time ?? null,
      });
    }
    return mockBackend.diagnoseOllama(signal, time);
  },

  /** Subscribes to live host SSE/bridge studio events (UI state, layouts, WCP, `svAgent`). */
  async subscribeStudioEvents(handlers: StudioEventHandlers): Promise<UnlistenFn> {
    if (isTauriRuntime()) {
      return connectLiveEventStream(handlers);
    }
    return mockBackend.subscribeStudioEvents(handlers);
  },

  /** Subscribes specifically to live {@link UiState} updates. */
  async subscribeUiState(onEvent: (state: UiState) => void): Promise<UnlistenFn> {
    if (isTauriRuntime()) {
      return connectLiveEventStream({ onUiState: onEvent });
    }
    return mockBackend.subscribeUiState(onEvent);
  },

  // --- Feature Panels & Interactive Debug RPCs ---

  /** Fetches the RTL code & functional coverage report (`svCov`). */
  async getCoverage(): Promise<CoverageReportPayload> {
    if (isTauriRuntime()) {
      return invokeEndpoint<CoverageReportPayload>("/rpc/coverage");
    }
    return mockBackend.getCoverage();
  },

  /** Fetches IEEE 1801 UPF 3.1 power domain telemetry (`svPower`). */
  async getPower(): Promise<PowerReportPayload> {
    if (isTauriRuntime()) {
      return invokeEndpoint<PowerReportPayload>("/rpc/power");
    }
    return mockBackend.getPower();
  },

  /** Fetches SVA assertion and cover summary telemetry (`svAssert`). */
  async getAssertions(): Promise<AssertionsReportPayload> {
    if (isTauriRuntime()) {
      return invokeEndpoint<AssertionsReportPayload>("/rpc/assertions");
    }
    return mockBackend.getAssertions();
  },

  /** Fetches compiler and elaboration diagnostics (`svDiag`). */
  async getDiagnostics(): Promise<DiagnosticsReportPayload> {
    if (isTauriRuntime()) {
      return invokeEndpoint<DiagnosticsReportPayload>("/rpc/diagnostics");
    }
    return mockBackend.getDiagnostics();
  },

  /** Applies a sticky IEEE 1800 `force` override on a live simulator signal. */
  async forceSignal(path: string, value: string): Promise<ForceActionResponse> {
    if (isTauriRuntime()) {
      return invokeEndpoint<ForceActionResponse>("/rpc/force", { path, value });
    }
    return mockBackend.forceSignal(path, value);
  },

  /** Releases an active `force` override on a live simulator signal. */
  async releaseSignal(path: string): Promise<ForceActionResponse> {
    if (isTauriRuntime()) {
      return invokeEndpoint<ForceActionResponse>("/rpc/release", { path });
    }
    return mockBackend.releaseSignal(path);
  },

  /** Applies a one-shot `deposit` value onto a live simulator signal. */
  async depositSignal(path: string, value: string): Promise<ForceActionResponse> {
    if (isTauriRuntime()) {
      return invokeEndpoint<ForceActionResponse>("/rpc/deposit", { path, value });
    }
    return mockBackend.depositSignal(path, value);
  },

  /** Lists all configured line, signal, and time breakpoints (`svDebug`). */
  async listBreakpoints(): Promise<BreakpointsResponse> {
    if (isTauriRuntime()) {
      return invokeEndpoint<BreakpointsResponse>("/rpc/breakpoints");
    }
    return mockBackend.listBreakpoints();
  },

  /** Adds a new breakpoint to the live simulator. */
  async addBreakpoint(bp: {
    kind: BreakpointKind;
    file?: string;
    line?: number;
    signal?: string;
    condition_value?: string;
    time?: number;
  }): Promise<BreakpointsResponse> {
    if (isTauriRuntime()) {
      return invokeEndpoint<BreakpointsResponse>("/rpc/breakpoints", { op: "add", ...bp });
    }
    return mockBackend.addBreakpoint(bp);
  },

  /** Enables or disables an existing breakpoint by ID. */
  async toggleBreakpoint(id: number, enabled?: boolean): Promise<BreakpointsResponse> {
    if (isTauriRuntime()) {
      return invokeEndpoint<BreakpointsResponse>("/rpc/breakpoints", {
        op: "toggle",
        id,
        enabled,
      });
    }
    return mockBackend.toggleBreakpoint(id, enabled);
  },

  /** Deletes a breakpoint by ID. */
  async deleteBreakpoint(id: number): Promise<BreakpointsResponse> {
    if (isTauriRuntime()) {
      return invokeEndpoint<BreakpointsResponse>("/rpc/breakpoints", { op: "delete", id });
    }
    return mockBackend.deleteBreakpoint(id);
  },

  /** Re-compiles and re-simulates the active design while preserving watched signals and cursors. */
  async reloadWorkspace(): Promise<WorkspaceSummary> {
    if (isTauriRuntime()) {
      return invoke<WorkspaceSummary>("reload_workspace", {});
    }
    return mockBackend.reloadWorkspace();
  },

  /** Traces active downstream fan-out loads driven by `signal` at `time`. */
  async traceActiveLoads(signal: string, time?: number): Promise<ActiveLoadsPayload> {
    if (isTauriRuntime()) {
      return invoke<ActiveLoadsPayload>("trace_active_loads", {
        signal,
        ...(time !== undefined ? { time } : {}),
      });
    }
    return mockBackend.traceActiveLoads(signal, time);
  },

  /** Sends a Waveform Control Protocol (WCP v0) JSON command to the host. */
  async sendWcp(command: Record<string, unknown>): Promise<Record<string, unknown>> {
    if (isTauriRuntime()) {
      return invokeEndpoint<Record<string, unknown>>("/api/wcp", command);
    }
    return { type: "response", ok: true, command: String(command.command ?? "noop") };
  },

  /** Rewinds the live simulator to `time` using checkpoints or deterministic replay. */
  async simRewind(time: number): Promise<RewindResponse> {
    if (isTauriRuntime()) {
      return invoke<RewindResponse>("sim_rewind", { time });
    }
    return mockBackend.simRewind(time);
  },

  /** Fetches the current `svDiff` waveform mismatch span overlay. */
  async getDiffOverlay(): Promise<DiffOverlayPayload> {
    if (isTauriRuntime()) {
      return invoke<DiffOverlayPayload>("get_diff_overlay", {});
    }
    return mockBackend.getDiffOverlay();
  },

  /** Clears the active `svDiff` waveform mismatch span overlay. */
  async clearDiffOverlay(): Promise<DiffOverlayPayload> {
    if (isTauriRuntime()) {
      return invoke<DiffOverlayPayload>("clear_diff_overlay", {});
    }
    return mockBackend.clearDiffOverlay();
  },

  /** Fetches UVM 1.2 component topology, objection ledger, and RAL register telemetry (`svUVM`). */
  async getUvmReport(): Promise<UvmReportPayload> {
    if (isTauriRuntime()) {
      return invoke<UvmReportPayload>("get_uvm_report", {});
    }
    return mockBackend.getUvmReport();
  },

  /** Compiles and verifies a proposed RTL source patch in an isolated sandbox run. */
  async verifyRtlPatch(
    path: string,
    source: string,
    maxTime?: number,
  ): Promise<VerifyPatchReceipt> {
    if (isTauriRuntime()) {
      return invoke<VerifyPatchReceipt>("verify_rtl_patch", {
        path,
        source,
        ...(maxTime !== undefined ? { maxTime } : {}),
      });
    }
    return mockBackend.verifyRtlPatch(path, source);
  },

  /** Attaches an RTL source directory or `.f` filelist onto an open waveform workspace. */
  async attachSources(
    path?: string,
    kind: "folder" | "file" = "folder",
  ): Promise<WorkspaceSummary> {
    if (isTauriRuntime()) {
      return invoke<WorkspaceSummary>("attach_sources", {
        ...(path ? { path } : {}),
        kind,
      });
    }
    throw new Error("Attaching local sources requires the SV++ host.");
  },

  /** Fetches the parsed file/module/signal outline for the `svSource` code browser. */
  async getSourceOutline(): Promise<SourceOutlinePayload> {
    if (isTauriRuntime()) {
      return invoke<SourceOutlinePayload>("get_source_outline", {});
    }
    return mockBackend.getSourceOutline();
  },

  /** Traces declaration, drivers, or active loads for a source symbol at `line`/`time`. */
  async traceCodeSymbol(params: {
    action: CodeTraceAction;
    symbol: string;
    file?: string | null;
    line?: number;
    time?: number;
  }): Promise<CodeTraceResult> {
    if (isTauriRuntime()) {
      return invoke<CodeTraceResult>("trace_code_symbol", {
        action: params.action,
        symbol: params.symbol,
        ...(params.file ? { file: params.file } : {}),
        ...(params.line !== undefined ? { line: params.line } : {}),
        ...(params.time !== undefined ? { time: params.time } : {}),
      });
    }
    return mockBackend.traceCodeSymbol(params);
  },
};
