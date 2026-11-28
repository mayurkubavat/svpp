// Live Human-in-the-Loop `UiDecision` Proposal Cards + Local Ollama Copilot Dock.
// Displays Pending / Resolved / Dismissed HITL decision cards with option clicks & notes,
// and an intent-aware Ollama copilot with live health/model status, streaming progress,
// Cancel support, conversational chat rendering, and clickable `file:line` citations.

import { useState } from "react";
import { isConversationalIntent } from "../contracts/evidenceContract";
import type { CopilotMessage, OllamaStatusPayload, UiDecision } from "../types";

function parseLoc(citation: string): { file: string; line: number } | null {
  const idx = citation.lastIndexOf(":");
  if (idx <= 0) return null;
  const file = citation.slice(0, idx);
  const line = Number(citation.slice(idx + 1));
  if (!Number.isFinite(line) || line <= 0) return null;
  return { file, line };
}

export function ProposalsCopilot({
  decisions,
  mcpDecisionIds,
  mcpBridgeEnabled,
  messages,
  ollamaUrl,
  ollamaStatus,
  aiLoading,
  aiProgressLabel,
  c1,
  onResolveDecision,
  onDismissDecision,
  onAskOllama,
  onDiagnoseOllama,
  onCancelOllama,
  onRefreshOllamaStatus,
  onJumpSource,
}: {
  decisions: UiDecision[];
  mcpDecisionIds?: number[];
  mcpBridgeEnabled?: boolean;
  messages: CopilotMessage[];
  ollamaUrl: string;
  ollamaStatus?: OllamaStatusPayload | null;
  aiLoading: boolean;
  aiProgressLabel?: string | null;
  c1: number | null;
  onResolveDecision: (decisionId: number, optionId: string, note?: string) => void;
  onDismissDecision: (decisionId: number) => void;
  onAskOllama: (question: string) => void;
  onDiagnoseOllama: () => void;
  onCancelOllama?: () => void;
  onRefreshOllamaStatus?: () => void;
  onJumpSource: (file: string, line: number) => void;
}) {
  const [notes, setNotes] = useState<Record<number, string>>({});
  const [prompt, setPrompt] = useState("");
  const pendingCount = decisions.filter((d) => d.status.state === "pending").length;
  const mcpIdSet = new Set(mcpDecisionIds ?? []);

  const statusText = aiLoading
    ? (aiProgressLabel ?? "Streaming…")
    : ollamaStatus?.reachable
      ? (ollamaStatus.active_model ?? ollamaStatus.models[0] ?? "online")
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

  return (
    <div className="pane-column proposals-copilot" data-testid="proposals-copilot">
      {/* Section 1: Human-in-the-Loop Decision Cards */}
      <div className="pane-bar">
        <span className="strong small">HITL Decisions</span>
        {pendingCount > 0 && (
          <span className="status-pill pill-warn mono">{pendingCount} pending</span>
        )}
        <span className="spacer" />
        <span className="muted small mono">
          {mcpBridgeEnabled ? "MCP bridge synced" : "svpp.ui_state/1"}
        </span>
      </div>

      <div className="decisions-list" role="list" aria-label="Decision cards">
        {decisions.length === 0 ? (
          <p className="empty small">
            No active decision cards. External <code>sv++ mcp</code> agents, <code>--driver</code> clients, or X-origin alerts propose interactive cards here.
          </p>
        ) : (
          decisions.map((dec) => {
            const fromMcp = mcpIdSet.has(dec.id);
            return (
              <article
                key={dec.id}
                role="listitem"
                className={`decision-card state-${dec.status.state} ${fromMcp ? "from-mcp" : ""}`}
              >
                <header className="decision-head">
                  <span className="strong">{dec.title}</span>
                  <span className="spacer" />
                  {fromMcp && (
                    <span
                      className="status-pill pill-mcp mono"
                      title="Proposed by external sv++ mcp agent over live mailbox bridge"
                    >
                      MCP Agent
                    </span>
                  )}
                  <span className={`status-pill pill-${dec.status.state} mono`}>
                    {dec.status.state}
                  </span>
                </header>
                <p className="decision-summary small dim">{dec.summary}</p>
                {fromMcp && dec.status.state === "pending" && (
                  <p className="small mono mcp-wait-hint">
                    External MCP agent is waiting — click an option to send reply via live bridge.
                  </p>
                )}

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
                          <span className="small muted">{opt.description}</span>
                        </button>
                      ))}
                    </div>
                    <div className="decision-note-row">
                      <input
                        className="tool-input small"
                        placeholder="Optional guidance note for agent…"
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
                    Dismissed by engineer.{fromMcp ? " (synced to MCP)" : ""}
                  </p>
                )}
              </article>
            );
          })
        )}
      </div>

      {/* Section 2: Local Ollama Copilot */}
      <div className="pane-bar copilot-bar">
        <span className="strong small">Ollama Copilot</span>
        <button
          type="button"
          className="driver-pill ollama-inline-pill mono small"
          data-testid="copilot-ollama-status"
          title={
            ollamaStatus?.reachable
              ? `Local Ollama reachable at ${ollamaStatus.url} (${ollamaStatus.models.length} models). Click to refresh.`
              : `Local Ollama status at ${ollamaUrl}${ollamaStatus?.error ? `: ${ollamaStatus.error}` : ""}. Click to probe.`
          }
          onClick={() => onRefreshOllamaStatus?.()}
        >
          <span className={`driver-dot ${dotClass}`} />
          <span className="ellipsis">{statusText}</span>
        </button>
        <span className="spacer" />
        {aiLoading && onCancelOllama && (
          <button
            type="button"
            className="btn small btn-danger"
            data-testid="ollama-cancel-btn"
            onClick={onCancelOllama}
          >
            Cancel
          </button>
        )}
        <button
          type="button"
          className="btn small active"
          disabled={aiLoading}
          onClick={onDiagnoseOllama}
        >
          {aiLoading ? "Thinking…" : `Diagnose @ C1${c1 !== null ? ` (${c1})` : ""}`}
        </button>
      </div>

      <div className="copilot-messages" aria-label="Copilot conversation">
        {messages.length === 0 ? (
          <p className="empty small">
            Ask a general SystemVerilog question, inquire about a signal or X-origin, or click <strong>Diagnose @ C1</strong>. Bounded <code>svpp.evidence/1</code> context is attached only when relevant and stays strictly local.
          </p>
        ) : (
          messages.map((m) => {
            const isChatOnly =
              m.role === "assistant" &&
              (m.usedEvidence === false ||
                (m.usedEvidence === undefined &&
                  isConversationalIntent(m.intent) &&
                  m.citations.length === 0));
            const isEvidenceBacked =
              m.role === "assistant" && !isChatOnly && (m.usedEvidence === true || m.citations.length > 0);

            return (
              <div
                key={m.id}
                className={`copilot-msg role-${m.role}${m.streaming ? " is-streaming" : ""}${m.cancelled ? " is-cancelled" : ""}`}
                data-intent={m.intent ?? undefined}
                data-used-evidence={m.usedEvidence !== undefined ? String(m.usedEvidence) : undefined}
              >
                <div className="copilot-msg-head small">
                  <span className="strong">{m.headline}</span>
                  <span className="copilot-head-meta">
                    {m.streaming && (
                      <span className="status-pill pill-warn mono" data-testid="copilot-streaming-pill">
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
                <pre className="copilot-msg-body">
                  {m.detail || (m.streaming ? "Waiting for local Ollama tokens…" : "")}
                </pre>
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
              </div>
            );
          })
        )}
      </div>

      <form
        className="copilot-form"
        onSubmit={(e) => {
          e.preventDefault();
          if (!prompt.trim() || aiLoading) return;
          onAskOllama(prompt);
          setPrompt("");
        }}
      >
        <input
          className="tool-input small"
          placeholder="Ask Ollama a question or debug a signal/X-origin…"
          aria-label="Ask Ollama"
          value={prompt}
          disabled={aiLoading}
          onChange={(e) => setPrompt(e.target.value)}
        />
        {aiLoading && onCancelOllama ? (
          <button type="button" className="btn small btn-danger" onClick={onCancelOllama}>
            Stop
          </button>
        ) : (
          <button type="submit" className="btn small" disabled={!prompt.trim() || aiLoading}>
            Ask
          </button>
        )}
      </form>
    </div>
  );
}
