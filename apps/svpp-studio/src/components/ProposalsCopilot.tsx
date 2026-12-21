// Optional SV++ `svAgent` Pane:
// - Minimal 1-row header: thread switcher, context/KV-cache pill, /compact, Settings popover, + New Chat
// - Zero empty HITL chrome (inline HITL approval cards appear inside the chat stream only when active)
// - Rich GFM Markdown + clickable DV signal/time/file chips + follow-up action chips
// - Collapsible single-line tool-call cards with expandable svpp.evidence/1 payload
// - Unified bottom composer with @mention & /slash autocomplete, removable context chips,
//   Agent/Ask mode toggle, Live Model Picker (VRAM dot + capability badges), and Send/Stop control

import { useEffect, useMemo, useRef, useState } from "react";
import { isConversationalIntent } from "../contracts/evidenceContract";
import type {
  ChatMetricsPayload,
  CopilotMessage,
  CopilotMode,
  CopilotSettings,
  CopilotThreadSummary,
  CopilotToolCallRecord,
  OllamaModelInfo,
  OllamaStatusPayload,
  UiDecision,
  VerifyPatchReceipt,
} from "../types";
import { MarkdownRenderer } from "./MarkdownRenderer";
import { PortalMenu } from "./PortalMenu";

function SnippetResult({ receipt }: { receipt: VerifyPatchReceipt }) {
  const current = receipt.schema === "svpp.verify_patch/2";
  const failed = current && receipt.verdict === "FAIL";
  let label = "Fix unverified · Rerun original test";
  if (failed) label = "Snippet failed";
  else if (current && receipt.reason === "preview") label = "Preview only · Not run";
  else if (current && receipt.reason === "time_limit") label = "Time limit · Fix unverified";
  else if (current && receipt.reason === "interrupted") label = "Stopped · Fix unverified";

  return (
    <span
      className={`cov-bin-chip mono small ${failed ? "bin-hole" : ""}`}
      data-testid="copilot-verify-receipt"
      role="status"
      title={current
        ? receipt.compile_errors[0] ?? receipt.summary
        : "Legacy snippet result. Rerun the original test."}
    >
      {label}
    </span>
  );
}

function parseLoc(citation: string): { file: string; line: number } | null {
  const idx = citation.lastIndexOf(":");
  if (idx <= 0) return null;
  const file = citation.slice(0, idx);
  const line = Number(citation.slice(idx + 1));
  if (!Number.isFinite(line) || line <= 0) return null;
  return { file, line };
}

function formatCompactArgs(argsJson: string): string {
  try {
    const obj = JSON.parse(argsJson) as Record<string, unknown>;
    const entries = Object.entries(obj);
    if (entries.length === 0) return "";
    return entries
      .slice(0, 3)
      .map(([k, v]) => {
        if (k === "time") return `t=${String(v)}`;
        if (typeof v === "string") {
          const short = v.includes(".") ? v.split(".").pop() ?? v : v;
          return short;
        }
        return `${k}=${String(v)}`;
      })
      .join(", ");
  } catch {
    return "";
  }
}

function ToolCallRow({ tc }: { tc: CopilotToolCallRecord }) {
  const [expanded, setExpanded] = useState(false);
  const compactArgs = formatCompactArgs(tc.arguments_json);
  const icon = tc.status === "running" ? null : tc.ok ? "✓" : "✕";

  return (
    <div
      className={`tool-call-card status-${tc.status}`}
      data-testid={`tool-call-card-${tc.call_id}`}
    >
      <button
        type="button"
        className="tool-call-row"
        aria-expanded={expanded}
        onClick={() => setExpanded((v) => !v)}
      >
        {tc.status === "running" ? (
          <span className="tool-pulse-dot" aria-hidden="true" />
        ) : (
          <span className={`tool-status-icon ${tc.ok ? "ok" : "err"}`}>{icon}</span>
        )}
        <span className="tool-call-sig mono">
          {tc.tool}({compactArgs})
        </span>
        {tc.summary && <span className="tool-call-summary muted ellipsis">· {tc.summary}</span>}
        <span className="spacer" />
        <span className="tool-chevron muted">{expanded ? "▾" : "▸"}</span>
      </button>
      {expanded && (
        <div className="tool-call-detail" data-testid={`tool-call-detail-${tc.call_id}`}>
          <div className="tool-detail-label small muted">Arguments</div>
          <pre className="tool-detail-pre mono">{tc.arguments_json || "{}"}</pre>
          <div className="tool-detail-label small muted">
            {tc.evidence_json ? "Output (svpp.evidence/1)" : "Output"}
          </div>
          <pre className="tool-detail-pre mono">
            {tc.evidence_json || tc.output_json || "(pending)"}
          </pre>
        </div>
      )}
    </div>
  );
}

interface SlashCommandItem {
  cmd: string;
  label: string;
  desc: string;
}

const SLASH_COMMANDS: SlashCommandItem[] = [
  { cmd: "/diagnose", label: "/diagnose", desc: "Diagnose active X-origin or failure @ C1" },
  { cmd: "/cone", label: "/cone", desc: "Trace active driver cone for selected signal" },
  { cmd: "/xorigin", label: "/xorigin", desc: "Find causal X-origin for selected signal" },
  { cmd: "/explain", label: "/explain", desc: "Explain loaded RTL module & behavior" },
  { cmd: "/compact", label: "/compact", desc: "Summarize older turns into pinned memory" },
  { cmd: "/clear", label: "/clear", desc: "Clear messages in the active thread" },
];

const KEEP_ALIVE_OPTIONS = ["5m", "15m", "60m", "24h", "-1"];

/** Props for {@link ProposalsCopilot}. */
export interface ProposalsCopilotProps {
  decisions: UiDecision[];
  mcpDecisionIds?: number[];
  mcpBridgeEnabled?: boolean;
  messages: CopilotMessage[];
  ollamaUrl: string;
  ollamaStatus?: OllamaStatusPayload | null;
  aiLoading: boolean;
  aiProgressLabel?: string | null;
  c1: number | null;
  c2?: number | null;
  selectedSignal?: string | null;
  knownSignals?: string[];
  sourceFiles?: string[];
  threads?: CopilotThreadSummary[];
  activeThreadId?: string;
  settings?: CopilotSettings;
  metrics?: ChatMetricsPayload | null;
  onResolveDecision: (decisionId: number, optionId: string, note?: string) => void;
  onDismissDecision: (decisionId: number) => void;
  onAskOllama: (question: string, mentions?: string[]) => void;
  onDiagnoseOllama: () => void;
  onCancelOllama?: () => void;
  onRefreshOllamaStatus?: () => void;
  onSelectModel?: (model: string) => void;
  onModeChange?: (mode: CopilotMode) => void;
  onUpdateSettings?: (partial: Partial<CopilotSettings>) => void;
  onNewThread?: () => void;
  onSwitchThread?: (threadId: string) => void;
  onClearThread?: () => void;
  onCompactThread?: () => void;
  onJumpSource: (file: string, line: number) => void;
  onJumpSignalTime?: (signal: string | null, time: number) => void;
  onOpenCone?: (signal: string) => void;
  onOpenWhatIf?: (signal?: string | null) => void;
  onVerifyPatch?: (path: string, patchedCode: string, messageId: string) => void;
}

function extractSvCodeBlock(markdown: string): string | null {
  const m = markdown.match(/```(?:sv|systemverilog|verilog)\s*\n([\s\S]*?)```/i);
  if (m && m[1]?.trim()) return m[1].trim();
  const generic = markdown.match(/```\s*\n([\s\S]*?\bmodule\b[\s\S]*?\bendmodule\b[\s\S]*?)```/i);
  return generic && generic[1]?.trim() ? generic[1].trim() : null;
}

function extractTimestampChips(text: string): number[] {
  const out = new Set<number>();
  const re = /\[(\d+)\s*(?:ns|ps|fs|us|ms|t)?\]|@t=(\d+)/gi;
  let m: RegExpExecArray | null;
  while ((m = re.exec(text)) !== null) {
    const val = Number.parseInt(m[1] ?? m[2] ?? "", 10);
    if (Number.isFinite(val) && val >= 0) out.add(val);
    if (out.size >= 4) break;
  }
  return Array.from(out);
}

/**
 * Optional right-pane `svAgent` assistant and HITL decision review panel.
 *
 * Always collapsed by default (`paneVisibility.right = false`) and opened only
 * when the user explicitly toggles it on.
 */
export function ProposalsCopilot({
  decisions,
  mcpDecisionIds,
  messages,
  ollamaUrl,
  ollamaStatus,
  aiLoading,
  aiProgressLabel,
  c1,
  c2 = null,
  selectedSignal = null,
  knownSignals = [],
  sourceFiles = [],
  threads = [],
  activeThreadId = "thread-1",
  settings,
  metrics = null,
  onResolveDecision,
  onDismissDecision,
  onAskOllama,
  onDiagnoseOllama,
  onCancelOllama,
  onRefreshOllamaStatus,
  onSelectModel,
  onModeChange,
  onUpdateSettings,
  onNewThread,
  onSwitchThread,
  onClearThread,
  onCompactThread,
  onJumpSource,
  onJumpSignalTime,
  onOpenCone,
  onOpenWhatIf,
  onVerifyPatch,
}: ProposalsCopilotProps) {
  const [notes, setNotes] = useState<Record<number, string>>({});
  const [prompt, setPrompt] = useState("");
  const [mentions, setMentions] = useState<string[]>([]);
  const [acIdx, setAcIdx] = useState(0);
  const [dismissedPrompt, setDismissedPrompt] = useState<string | null>(null);
  const [promptHistory, setPromptHistory] = useState<string[]>([]);
  const [historyIdx, setHistoryIdx] = useState(-1);
  const [historyDraft, setHistoryDraft] = useState("");
  const [settingsOpen, setSettingsOpen] = useState(false);
  const [draftInstructions, setDraftInstructions] = useState(settings?.custom_instructions ?? "");
  const [draftKeepAlive, setDraftKeepAlive] = useState(settings?.keep_alive ?? "60m");
  const inputRef = useRef<HTMLTextAreaElement | null>(null);
  const composerRef = useRef<HTMLFormElement | null>(null);
  const activeOptionRef = useRef<HTMLButtonElement | null>(null);

  const mcpIdSet = new Set(mcpDecisionIds ?? []);
  const mode: CopilotMode = settings?.mode ?? "agent";
  const keepAlive = settings?.keep_alive ?? "60m";

  const modelInfos: OllamaModelInfo[] = useMemo(() => {
    if (ollamaStatus?.model_infos && ollamaStatus.model_infos.length > 0) {
      return ollamaStatus.model_infos;
    }
    return (ollamaStatus?.models ?? []).map((name) => {
      const low = name.toLowerCase();
      const isVl = low.includes("vl") || low.includes("vision") || low.includes("llava");
      const tools =
        !isVl &&
        (low.includes("qwen2.5") ||
          low.includes("qwen3") ||
          low.includes("llama3.1") ||
          low.includes("llama3.2") ||
          low.includes("mistral"));
      return {
        name,
        size_bytes: 0,
        parameter_size: "",
        quantization: "",
        family: "",
        loaded_in_vram: false,
        context_length: 32768,
        capabilities: { tools, chat: true, vision: isVl, vision_only_warning: isVl },
      };
    });
  }, [ollamaStatus]);

  const activeModelName =
    settings?.selected_model ??
    ollamaStatus?.selected_model ??
    ollamaStatus?.active_model ??
    modelInfos[0]?.name ??
    "";

  const activeModelInfo = useMemo(
    () => modelInfos.find((m) => m.name === activeModelName) ?? null,
    [modelInfos, activeModelName],
  );

  // Detect active `@` mention token or `/` slash command at cursor.
  const atMatch = prompt.match(/(?:^|\s)@([A-Za-z0-9_./-]*)$/);
  const slashMatch = prompt.match(/^\/([a-z]*)$/);

  const mentionCandidates = useMemo(() => {
    if (!atMatch) return [];
    const q = atMatch[1].toLowerCase();
    const base: { token: string; tag: string; detail: string }[] = [
      { token: "@C1", tag: "cursor", detail: c1 !== null ? `Primary cursor t=${c1}` : "Primary cursor" },
      { token: "@C2", tag: "cursor", detail: c2 !== null ? `Secondary cursor t=${c2}` : "Secondary cursor" },
      { token: "@coverage", tag: "fc4sc", detail: "Functional coverage summary" },
      { token: "@power", tag: "upf", detail: "UPF 3.1 power domain status" },
      ...sourceFiles.slice(0, 8).map((f) => ({ token: `@${f}`, tag: "file", detail: "RTL source" })),
      ...knownSignals.slice(0, 16).map((s) => ({ token: `@${s}`, tag: "signal", detail: "Hierarchy signal" })),
    ];
    return base.filter((c) => c.token.toLowerCase().includes(q) && !mentions.includes(c.token)).slice(0, 8);
  }, [atMatch, c1, c2, sourceFiles, knownSignals, mentions]);

  const slashCandidates = useMemo(() => {
    if (!slashMatch) return [];
    const q = slashMatch[1].toLowerCase();
    return SLASH_COMMANDS.filter((c) => c.cmd.slice(1).includes(q));
  }, [slashMatch]);

  const mentionOpen = mentionCandidates.length > 0 && dismissedPrompt !== prompt;
  const slashOpen = !mentionOpen && slashCandidates.length > 0 && dismissedPrompt !== prompt;
  const activeCount = mentionOpen ? mentionCandidates.length : slashOpen ? slashCandidates.length : 0;
  const safeAcIdx = activeCount > 0 ? Math.min(acIdx, activeCount - 1) : 0;

  useEffect(() => {
    setAcIdx(0);
  }, [mentionOpen, slashOpen, mentionCandidates.length, slashCandidates.length]);

  useEffect(() => {
    if (activeCount > 0) {
      activeOptionRef.current?.scrollIntoView?.({ block: "nearest" });
    }
  }, [safeAcIdx, activeCount]);

  const insertMention = (token: string) => {
    setMentions((prev) => (prev.includes(token) ? prev : [...prev, token]));
    setPrompt((prev) => prev.replace(/(?:^|\s)@[A-Za-z0-9_./-]*$/, (m) => (m.startsWith(" ") ? " " : "")));
    setDismissedPrompt(null);
    setAcIdx(0);
    inputRef.current?.focus();
  };

  const executeSlashCommand = (cmd: string) => {
    setPromptHistory((prev) => (prev[prev.length - 1] === cmd ? prev : [...prev.slice(-49), cmd]));
    setHistoryIdx(-1);
    setHistoryDraft("");
    setDismissedPrompt(null);
    setPrompt("");
    if (cmd === "/compact") {
      onCompactThread?.();
      return;
    }
    if (cmd === "/clear") {
      onClearThread?.();
      return;
    }
    if (cmd === "/diagnose") {
      onDiagnoseOllama();
      return;
    }
    const target = selectedSignal ?? knownSignals[knownSignals.length - 1] ?? "data_out";
    if (cmd === "/cone") {
      onAskOllama(`Trace the active driver cone for ${target} at C1.`, mentions);
      return;
    }
    if (cmd === "/xorigin") {
      onAskOllama(`Find the causal X-origin for ${target} at C1.`, mentions);
      return;
    }
    if (cmd === "/explain") {
      onAskOllama("Explain the loaded RTL design, signals, and any verification issues.", mentions);
      return;
    }
  };

  const handleSubmit = () => {
    const trimmed = prompt.trim();
    if (!trimmed || aiLoading) return;
    if (trimmed.startsWith("/")) {
      const firstWord = trimmed.split(/\s+/)[0].toLowerCase();
      if (SLASH_COMMANDS.some((s) => s.cmd === firstWord)) {
        executeSlashCommand(firstWord);
        return;
      }
    }
    setPromptHistory((prev) => (prev[prev.length - 1] === trimmed ? prev : [...prev.slice(-49), trimmed]));
    setHistoryIdx(-1);
    setHistoryDraft("");
    setDismissedPrompt(null);
    onAskOllama(trimmed, mentions);
    setPrompt("");
    setMentions([]);
  };

  const statusText = aiLoading
    ? (aiProgressLabel ?? "Streaming…")
    : ollamaStatus?.reachable
      ? (activeModelName || "online")
      : ollamaStatus?.checked
        ? "offline"
        : ollamaUrl;

  const dotClass = aiLoading
    ? "busy"
    : ollamaStatus?.reachable
      ? "online"
      : ollamaStatus?.checked
        ? "offline"
        : "";

  const ctxPct = metrics ? Math.round(metrics.context_pct) : 0;
  const kvLabel = metrics
    ? `${ctxPct}% · ${metrics.kv_cache_likely_hit ? "KV hit" : "prefill"}`
    : "0% · ready";
  const kvTooltip = metrics
    ? `Context: ${metrics.context_pct}% of ${metrics.context_length} tok · prefill: ${Math.round(metrics.prompt_eval_ms)} ms (${metrics.prompt_eval_count} tok) · keep_alive: ${keepAlive}`
    : `KV-cache ready · keep_alive: ${keepAlive}`;

  const effectiveThreads: CopilotThreadSummary[] =
    threads.length > 0
      ? threads
      : [
          {
            id: activeThreadId,
            title: "New Chat",
            turn_count: 0,
            compaction_count: 0,
            message_count: messages.length,
            updated_at_ms: 0,
          },
        ];

  return (
    <div
      className="pane-column copilot-pane"
      data-testid="proposals-copilot"
      onKeyDown={(e) => {
        if (e.key === "Escape" && aiLoading) {
          e.preventDefault();
          onCancelOllama?.();
        }
      }}
    >
      {/* Responsive svAgent header (wraps cleanly at narrow widths 200-320px) */}
      <header className="copilot-header" data-testid="copilot-header">
        <select
          className="copilot-thread-select small"
          aria-label="Copilot thread"
          data-testid="copilot-thread-select"
          value={activeThreadId}
          onChange={(e) => onSwitchThread?.(e.target.value)}
        >
          {effectiveThreads.map((th) => (
            <option key={th.id} value={th.id}>
              {th.title}
            </option>
          ))}
        </select>

        <span
          className={`copilot-kv-pill mono ${metrics?.auto_compact_recommended ? "warn" : ""}`}
          data-testid="copilot-kv-pill"
          title={kvTooltip}
        >
          {kvLabel}
        </span>

        <button
          type="button"
          className="driver-pill copilot-status-chip mono small"
          data-testid="copilot-ollama-status"
          title={
            ollamaStatus?.reachable
              ? `Local Ollama reachable at ${ollamaStatus.url} (${ollamaStatus.models.length} models). Click to refresh.`
              : `Local Ollama at ${ollamaUrl}${ollamaStatus?.error ? `: ${ollamaStatus.error}` : ""}. Click to probe.`
          }
          onClick={() => onRefreshOllamaStatus?.()}
        >
          <span className={`driver-dot ${dotClass}`} />
          <span className="ellipsis">{statusText}</span>
        </button>

        <div className="copilot-header-actions">
          <button
            type="button"
            className={`copilot-icon-btn mono ${metrics?.auto_compact_recommended ? "accent-pulse" : ""}`}
            data-testid="copilot-compact-btn"
            title="Compact conversation (/compact)"
            aria-label="Compact conversation"
            disabled={aiLoading}
            onClick={() => onCompactThread?.()}
          >
            /c
          </button>

          <button
            type="button"
            className={`copilot-icon-btn ${settingsOpen ? "on" : ""}`}
            data-testid="copilot-settings-btn"
            title="Copilot settings (system instructions & keep_alive)"
            aria-label="Copilot settings"
            onClick={() => {
              setDraftInstructions(settings?.custom_instructions ?? "");
              setDraftKeepAlive(settings?.keep_alive ?? "60m");
              setSettingsOpen((v) => !v);
            }}
          >
            ⚙
          </button>

          <button
            type="button"
            className="copilot-icon-btn"
            data-testid="copilot-new-thread-btn"
            title="New Chat"
            aria-label="New chat"
            disabled={aiLoading}
            onClick={() => onNewThread?.()}
          >
            +
          </button>
        </div>
      </header>

      {/* Settings popover (custom system instructions + keep_alive residency) */}
      {settingsOpen && (
        <div className="copilot-settings-popover" data-testid="copilot-settings-popover">
          <div className="copilot-settings-row">
            <label className="small strong" htmlFor="copilot-keep-alive">
              Model Residency (keep_alive)
            </label>
            <select
              id="copilot-keep-alive"
              className="copilot-select small mono"
              value={draftKeepAlive}
              onChange={(e) => setDraftKeepAlive(e.target.value)}
            >
              {KEEP_ALIVE_OPTIONS.map((opt) => (
                <option key={opt} value={opt}>
                  {opt === "-1" ? "Forever (-1)" : opt}
                </option>
              ))}
            </select>
          </div>
          <label className="small strong" htmlFor="copilot-custom-inst">
            Custom System Instructions (static prefix suffix)
          </label>
          <textarea
            id="copilot-custom-inst"
            className="copilot-settings-textarea small"
            rows={3}
            placeholder="e.g. Always verify active-low reset polarity and cite RTL line numbers…"
            value={draftInstructions}
            onChange={(e) => setDraftInstructions(e.target.value)}
          />
          <div className="copilot-settings-actions">
            <button
              type="button"
              className="btn small"
              onClick={() => setSettingsOpen(false)}
            >
              Close
            </button>
            <button
              type="button"
              className="btn small copilot-primary-btn"
              onClick={() => {
                onUpdateSettings?.({
                  keep_alive: draftKeepAlive,
                  custom_instructions: draftInstructions,
                });
                setSettingsOpen(false);
              }}
            >
              Save
            </button>
          </div>
        </div>
      )}

      {/* Main conversation stream (with inline HITL approval cards ONLY when decisions exist!) */}
      <div className="copilot-stream" aria-label="Copilot conversation">
        {decisions.length > 0 && (
          <div className="inline-hitl-stream" role="list" aria-label="Approval cards" data-testid="inline-hitl-cards">
            {decisions.map((dec) => {
              const fromMcp = mcpIdSet.has(dec.id);
              return (
                <article
                  key={dec.id}
                  role="listitem"
                  className={`inline-hitl-card state-${dec.status.state} ${fromMcp ? "from-mcp" : ""}`}
                >
                  <header className="decision-head">
                    <span className="strong small">{dec.title}</span>
                    <span className="spacer" />
                    {fromMcp && (
                      <span className="status-pill pill-mcp mono" title="Proposed by sv++ mcp">
                        MCP Agent
                      </span>
                    )}
                    <span className={`status-pill pill-${dec.status.state} mono`}>
                      {dec.status.state}
                    </span>
                  </header>
                  <p className="decision-summary small dim">{dec.summary}</p>
                  {dec.status.state === "pending" ? (
                    <div className="decision-controls">
                      <div className="decision-options">
                        {dec.options.map((opt) => (
                          <button
                            key={opt.id}
                            type="button"
                            className="btn decision-opt-btn"
                            title={opt.description}
                            onClick={() => onResolveDecision(dec.id, opt.id, notes[dec.id])}
                          >
                            <span className="strong">{opt.label}</span>
                            {opt.description && <span className="small muted">{opt.description}</span>}
                          </button>
                        ))}
                      </div>
                      <div className="decision-note-row">
                        <input
                          className="tool-input small"
                          placeholder="Optional guidance note…"
                          aria-label={`Guidance note for decision ${dec.id}`}
                          value={notes[dec.id] ?? ""}
                          onChange={(e) =>
                            setNotes((prev) => ({ ...prev, [dec.id]: e.target.value }))
                          }
                        />
                        <button
                          type="button"
                          className="btn small"
                          onClick={() => onDismissDecision(dec.id)}
                        >
                          Dismiss
                        </button>
                      </div>
                    </div>
                  ) : dec.status.state === "resolved" ? (
                    <p className="small mono muted">
                      Chosen: <strong>{dec.status.option_id}</strong>
                      {dec.status.note ? ` · "${dec.status.note}"` : ""}
                      {fromMcp ? " · synced to MCP" : ""}
                    </p>
                  ) : (
                    <p className="small mono muted">
                      Dismissed.{fromMcp ? " (synced to MCP)" : ""}
                    </p>
                  )}
                </article>
              );
            })}
          </div>
        )}

        {messages.length === 0 ? (
          <div className="copilot-empty">
            <div className="copilot-empty-title">svAgent</div>
            <p className="small muted">
              Optional local Ollama assistant with KV-cache prefix reuse and 9 verification tools.
              Type <code>@</code> to attach signals/cursors or <code>/</code> for commands.
            </p>
            <div className="copilot-quick-chips">
              <button
                type="button"
                className="dv-action-chip small"
                disabled={aiLoading}
                onClick={onDiagnoseOllama}
              >
                Diagnose @ C1{c1 !== null ? ` (t=${c1})` : ""}
              </button>
              <button
                type="button"
                className="dv-action-chip small"
                disabled={aiLoading}
                onClick={() =>
                  onAskOllama("Summarize the loaded design and check for X-propagation or reset bugs.")
                }
              >
                Inspect Design
              </button>
              <button
                type="button"
                className="dv-action-chip small"
                disabled={aiLoading}
                onClick={() =>
                  onAskOllama("Trace the active driver cone for the failing output signal.")
                }
              >
                Trace Driver Cone
              </button>
            </div>
          </div>
        ) : (
          messages.map((m) => {
            const isChatOnly =
              m.role === "assistant" &&
              (m.usedEvidence === false ||
                (m.usedEvidence === undefined &&
                  isConversationalIntent(m.intent) &&
                  m.citations.length === 0 &&
                  (m.toolCalls?.length ?? 0) === 0));
            const isEvidenceBacked =
              m.role === "assistant" &&
              !isChatOnly &&
              (m.usedEvidence === true || m.citations.length > 0);
            const focusSig = selectedSignal ?? knownSignals[knownSignals.length - 1] ?? null;

            return (
              <div
                key={m.id}
                className={`copilot-turn role-${m.role}${m.streaming ? " is-streaming" : ""}${m.cancelled ? " is-cancelled" : ""}`}
                data-testid={`copilot-turn-${m.role}`}
                data-streaming={m.streaming ? "true" : "false"}
                data-intent={m.intent ?? undefined}
                data-used-evidence={m.usedEvidence !== undefined ? String(m.usedEvidence) : undefined}
              >
                <div className="copilot-turn-head small">
                  <span className="strong">{m.role === "user" ? "You" : m.headline}</span>
                  <span className="copilot-head-meta">
                    {m.streaming && (
                      <span className="status-pill pill-copilot mono" data-testid="copilot-streaming-pill">
                        streaming…
                      </span>
                    )}
                    {m.cancelled && (
                      <span className="status-pill pill-dismissed mono">cancelled</span>
                    )}
                    {!m.streaming && !m.cancelled && isChatOnly && (
                      <span className="status-pill copilot-chat-pill mono">chat</span>
                    )}
                    {!m.streaming && !m.cancelled && isEvidenceBacked && (
                      <span className="status-pill pill-mcp mono">svpp.evidence/1</span>
                    )}
                    {m.model && <span className="muted mono">{m.model}</span>}
                  </span>
                </div>

                {/* Collapsible tool call cards */}
                {m.toolCalls && m.toolCalls.length > 0 && (
                  <div className="tool-calls-list" data-testid="tool-calls-list">
                    {m.toolCalls.map((tc) => (
                      <ToolCallRow key={tc.call_id} tc={tc} />
                    ))}
                  </div>
                )}

                {m.role === "user" ? (
                  <div className="copilot-user-body">{m.detail}</div>
                ) : m.detail ? (
                  <MarkdownRenderer
                    text={m.detail}
                    knownSignals={knownSignals}
                    onJumpSource={onJumpSource}
                    onJumpSignalTime={onJumpSignalTime}
                  />
                ) : m.streaming ? (
                  <div className="copilot-thinking-inline small muted">
                    <span className="tool-pulse-dot" aria-hidden="true" />
                    Waiting for local Ollama tokens…
                  </div>
                ) : null}

                {/* Clickable file:line citations */}
                {isEvidenceBacked && m.citations.length > 0 && (
                  <div className="citation-row">
                    {m.citations.map((cit) => {
                      const parsed = parseLoc(cit);
                      return (
                        <button
                          key={cit}
                          type="button"
                          className="citation-badge mono"
                          onClick={() => parsed && onJumpSource(parsed.file, parsed.line)}
                        >
                          {cit}
                        </button>
                      );
                    })}
                  </div>
                )}

                {/* One-click DV follow-up action chips, clickable [timestamp] chips & Verify Patch receipt */}
                {m.role === "assistant" && !m.streaming && (() => {
                  const candidatePatch = extractSvCodeBlock(m.detail);
                  const tsChips = extractTimestampChips(m.detail);
                  const showRow = isEvidenceBacked || candidatePatch !== null || tsChips.length > 0 || !!m.verifyReceipt;
                  if (!showRow) return null;
                  return (
                    <div className="dv-followup-row" data-testid="dv-followup-chips">
                      {isEvidenceBacked && focusSig && onOpenCone && (
                        <button
                          type="button"
                          className="dv-action-chip small"
                          onClick={() => onOpenCone(focusSig)}
                        >
                          Open Causal Cone
                        </button>
                      )}
                      {isEvidenceBacked && c1 !== null && onJumpSignalTime && (
                        <button
                          type="button"
                          className="dv-action-chip small"
                          onClick={() => onJumpSignalTime(focusSig, c1)}
                        >
                          Jump C1
                        </button>
                      )}
                      {isEvidenceBacked && onOpenWhatIf && (
                        <button
                          type="button"
                          className="dv-action-chip small"
                          onClick={() => onOpenWhatIf(focusSig)}
                        >
                          What-If
                        </button>
                      )}
                      {tsChips.map((ts) => (
                        <button
                          key={`ts-${ts}`}
                          type="button"
                          className="dv-action-chip small mono"
                          data-testid={`copilot-ts-chip-${ts}`}
                          onClick={() => onJumpSignalTime?.(focusSig, ts)}
                        >
                          @{ts}
                        </button>
                      ))}
                      {candidatePatch && onVerifyPatch && (
                        <button
                          type="button"
                          className="dv-action-chip small strong"
                          data-testid="copilot-verify-patch-btn"
                          title="Run only this snippet with simulator file I/O disabled. The project test will not run."
                          onClick={() => onVerifyPatch(sourceFiles[0] ?? "patched.sv", candidatePatch, m.id)}
                        >
                          Run snippet
                        </button>
                      )}
                      {m.verifyReceipt && <SnippetResult receipt={m.verifyReceipt} />}
                    </div>
                  );
                })()}
              </div>
            );
          })
        )}
      </div>

      {/* Unified Bottom Composer Box */}
      <form
        ref={composerRef}
        className="copilot-composer"
        onSubmit={(e) => {
          e.preventDefault();
          handleSubmit();
        }}
      >
        {/* @ mention autocomplete popover (portaled above composer so it never clips) */}
        <PortalMenu
          open={mentionOpen}
          onClose={() => setDismissedPrompt(prompt)}
          anchorEl={composerRef.current}
          placement="top-start"
          ignoreOutsideRef={composerRef}
          role="listbox"
          ariaLabel="Mention suggestions"
          testId="mention-popover"
          className="composer-autocomplete-portal"
          minWidth={220}
          maxWidth={340}
        >
          {mentionCandidates.map((item, idx) => {
            const active = idx === safeAcIdx;
            return (
              <button
                key={item.token}
                ref={active ? activeOptionRef : undefined}
                id={`mention-opt-${idx}`}
                type="button"
                role="option"
                aria-selected={active}
                data-active={active ? "true" : undefined}
                className={`composer-ac-item ${active ? "is-active" : ""}`}
                onMouseEnter={() => setAcIdx(idx)}
                onMouseDown={(e) => e.preventDefault()}
                onClick={() => insertMention(item.token)}
              >
                <span className="mono strong">{item.token}</span>
                <span className="ac-tag mono">{item.tag}</span>
                <span className="muted small ellipsis">{item.detail}</span>
              </button>
            );
          })}
        </PortalMenu>

        {/* / slash command autocomplete popover (portaled above composer) */}
        <PortalMenu
          open={slashOpen}
          onClose={() => setDismissedPrompt(prompt)}
          anchorEl={composerRef.current}
          placement="top-start"
          ignoreOutsideRef={composerRef}
          role="listbox"
          ariaLabel="Slash commands"
          testId="slash-popover"
          className="composer-autocomplete-portal"
          minWidth={220}
          maxWidth={340}
        >
          {slashCandidates.map((sc, idx) => {
            const active = idx === safeAcIdx;
            return (
              <button
                key={sc.cmd}
                ref={active ? activeOptionRef : undefined}
                id={`slash-opt-${idx}`}
                type="button"
                role="option"
                aria-selected={active}
                data-active={active ? "true" : undefined}
                className={`composer-ac-item ${active ? "is-active" : ""}`}
                onMouseEnter={() => setAcIdx(idx)}
                onMouseDown={(e) => e.preventDefault()}
                onClick={() => executeSlashCommand(sc.cmd)}
              >
                <span className="mono strong">{sc.label}</span>
                <span className="muted small ellipsis">{sc.desc}</span>
              </button>
            );
          })}
        </PortalMenu>

        {/* Removable @mention context chips inside composer */}
        {mentions.length > 0 && (
          <div className="composer-chips" data-testid="composer-mention-chips">
            {mentions.map((chip) => (
              <span key={chip} className="composer-chip mono">
                {chip}
                <button
                  type="button"
                  className="composer-chip-x"
                  aria-label={`Remove ${chip}`}
                  onClick={() => setMentions((prev) => prev.filter((c) => c !== chip))}
                >
                  ×
                </button>
              </span>
            ))}
          </div>
        )}

        <textarea
          ref={inputRef}
          className="composer-textarea"
          rows={2}
          placeholder="Ask Copilot… (@signal, @C1, /diagnose, /compact)"
          aria-label="Ask Ollama"
          aria-expanded={mentionOpen || slashOpen}
          aria-activedescendant={
            mentionOpen
              ? `mention-opt-${safeAcIdx}`
              : slashOpen
                ? `slash-opt-${safeAcIdx}`
                : undefined
          }
          value={prompt}
          disabled={aiLoading}
          onChange={(e) => {
            setPrompt(e.target.value);
            if (dismissedPrompt !== null) setDismissedPrompt(null);
            if (historyIdx !== -1) setHistoryIdx(-1);
          }}
          onKeyDown={(e) => {
            if (mentionOpen) {
              if (e.key === "ArrowDown") {
                e.preventDefault();
                setAcIdx((i) => (i + 1) % mentionCandidates.length);
                return;
              }
              if (e.key === "ArrowUp") {
                e.preventDefault();
                setAcIdx((i) => (i - 1 + mentionCandidates.length) % mentionCandidates.length);
                return;
              }
              if (e.key === "Home") {
                e.preventDefault();
                setAcIdx(0);
                return;
              }
              if (e.key === "End") {
                e.preventDefault();
                setAcIdx(mentionCandidates.length - 1);
                return;
              }
              if (e.key === "Tab" || (e.key === "Enter" && !e.shiftKey)) {
                e.preventDefault();
                const chosen = mentionCandidates[safeAcIdx];
                if (chosen) insertMention(chosen.token);
                return;
              }
              if (e.key === "Escape") {
                e.preventDefault();
                setDismissedPrompt(prompt);
                return;
              }
            }
            if (slashOpen) {
              if (e.key === "ArrowDown") {
                e.preventDefault();
                setAcIdx((i) => (i + 1) % slashCandidates.length);
                return;
              }
              if (e.key === "ArrowUp") {
                e.preventDefault();
                setAcIdx((i) => (i - 1 + slashCandidates.length) % slashCandidates.length);
                return;
              }
              if (e.key === "Home") {
                e.preventDefault();
                setAcIdx(0);
                return;
              }
              if (e.key === "End") {
                e.preventDefault();
                setAcIdx(slashCandidates.length - 1);
                return;
              }
              if (e.key === "Tab") {
                e.preventDefault();
                const chosen = slashCandidates[safeAcIdx];
                if (chosen) {
                  setPrompt(chosen.cmd);
                }
                return;
              }
              if (e.key === "Enter" && !e.shiftKey) {
                e.preventDefault();
                const chosen = slashCandidates[safeAcIdx];
                if (chosen) executeSlashCommand(chosen.cmd);
                return;
              }
              if (e.key === "Escape") {
                e.preventDefault();
                setDismissedPrompt(prompt);
                return;
              }
            }

            if (e.key === "Escape") {
              if (aiLoading) {
                e.preventDefault();
                onCancelOllama?.();
              }
              return;
            }
            if (e.key === "Tab" && e.shiftKey) {
              e.preventDefault();
              onModeChange?.(mode === "agent" ? "ask" : "agent");
              return;
            }
            if (e.key === "ArrowUp" && !e.shiftKey && !e.metaKey && !e.ctrlKey && !e.altKey) {
              const selStart = e.currentTarget.selectionStart ?? 0;
              const canRecall =
                promptHistory.length > 0 &&
                (historyIdx >= 0 || prompt.length === 0 || (selStart === 0 && !prompt.includes("\n")));
              if (canRecall) {
                e.preventDefault();
                if (historyIdx === -1) {
                  setHistoryDraft(prompt);
                  const nextIdx = promptHistory.length - 1;
                  setHistoryIdx(nextIdx);
                  setPrompt(promptHistory[nextIdx]);
                  setDismissedPrompt(promptHistory[nextIdx]);
                } else if (historyIdx > 0) {
                  const nextIdx = historyIdx - 1;
                  setHistoryIdx(nextIdx);
                  setPrompt(promptHistory[nextIdx]);
                  setDismissedPrompt(promptHistory[nextIdx]);
                }
                return;
              }
            }
            if (
              e.key === "ArrowDown" &&
              !e.shiftKey &&
              !e.metaKey &&
              !e.ctrlKey &&
              !e.altKey &&
              historyIdx >= 0
            ) {
              e.preventDefault();
              if (historyIdx < promptHistory.length - 1) {
                const nextIdx = historyIdx + 1;
                setHistoryIdx(nextIdx);
                setPrompt(promptHistory[nextIdx]);
                setDismissedPrompt(promptHistory[nextIdx]);
              } else {
                setHistoryIdx(-1);
                setPrompt(historyDraft);
                setDismissedPrompt(null);
              }
              return;
            }
            if (e.key === "Enter" && !e.shiftKey) {
              e.preventDefault();
              handleSubmit();
            }
          }}
        />

        {activeModelInfo?.capabilities.vision_only_warning && mode === "agent" && (
          <div className="composer-model-warn small" data-testid="vision-model-warning">
            Note: <code>{activeModelInfo.name}</code> is a vision model without native tool calling;
            Copilot will auto-fallback to chat mode.
          </div>
        )}

        {/* Clean bottom toolbar: Mode toggle | Live Model Picker | Send / Stop */}
        <div className="composer-toolbar" data-testid="copilot-composer-toolbar">
          <div className="mode-toggle" role="group" aria-label="Copilot execution mode">
            <button
              type="button"
              className={`mode-btn ${mode === "agent" ? "on" : ""}`}
              data-testid="mode-btn-agent"
              title="Agent mode: executes simulation & What-If tools directly"
              onClick={() => onModeChange?.("agent")}
            >
              Agent
            </button>
            <button
              type="button"
              className={`mode-btn ${mode === "ask" ? "on" : ""}`}
              data-testid="mode-btn-ask"
              title="Ask mode: proposes inline HITL approval cards before mutating simulation"
              onClick={() => onModeChange?.("ask")}
            >
              Ask
            </button>
          </div>

          <div className="model-picker-wrap">
            {activeModelInfo?.loaded_in_vram && (
              <span
                className="vram-dot"
                data-testid="vram-loaded-dot"
                title="Loaded in VRAM"
              />
            )}
            <select
              className="composer-model-select mono small"
              aria-label="Select Ollama model"
              data-testid="copilot-model-picker"
              value={activeModelName}
              onChange={(e) => onSelectModel?.(e.target.value)}
            >
              {modelInfos.length === 0 ? (
                <option value="">No local models</option>
              ) : (
                modelInfos.map((mi) => {
                  const badges = [
                    mi.capabilities.tools ? "tools" : null,
                    mi.capabilities.vision ? "vision" : null,
                    !mi.capabilities.tools && !mi.capabilities.vision ? "chat" : null,
                  ]
                    .filter(Boolean)
                    .join("·");
                  const vram = mi.loaded_in_vram ? "● " : "";
                  return (
                    <option key={mi.name} value={mi.name}>
                      {`${vram}${mi.name} [${badges}]`}
                    </option>
                  );
                })
              )}
            </select>
          </div>

          {aiLoading && onCancelOllama ? (
            <button
              type="button"
              className="btn small btn-danger copilot-send-action"
              data-testid="ollama-cancel-btn"
              onClick={onCancelOllama}
            >
              Stop
            </button>
          ) : (
            <button
              type="submit"
              className="btn small copilot-send-btn copilot-send-action"
              data-testid="copilot-send-btn"
              disabled={!prompt.trim() || aiLoading}
            >
              Send
            </button>
          )}
        </div>
      </form>
    </div>
  );
}
