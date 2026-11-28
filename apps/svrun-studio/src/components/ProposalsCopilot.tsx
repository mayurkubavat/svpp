// Live Human-in-the-Loop `UiDecision` Proposal Cards + Local Ollama Copilot Dock.
// Displays Pending / Resolved / Dismissed HITL decision cards with option clicks & notes,
// and an Ollama copilot with `Ask`, `Diagnose @ C1`, and clickable `file:line` citations.

import { useState } from "react";
import type { CopilotMessage, UiDecision } from "../types";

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
  aiLoading,
  c1,
  onResolveDecision,
  onDismissDecision,
  onAskOllama,
  onDiagnoseOllama,
  onJumpSource,
}: {
  decisions: UiDecision[];
  mcpDecisionIds?: number[];
  mcpBridgeEnabled?: boolean;
  messages: CopilotMessage[];
  ollamaUrl: string;
  aiLoading: boolean;
  c1: number | null;
  onResolveDecision: (decisionId: number, optionId: string, note?: string) => void;
  onDismissDecision: (decisionId: number) => void;
  onAskOllama: (question: string) => void;
  onDiagnoseOllama: () => void;
  onJumpSource: (file: string, line: number) => void;
}) {
  const [notes, setNotes] = useState<Record<number, string>>({});
  const [prompt, setPrompt] = useState("");
  const pendingCount = decisions.filter((d) => d.status.state === "pending").length;
  const mcpIdSet = new Set(mcpDecisionIds ?? []);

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
          {mcpBridgeEnabled ? "MCP bridge synced" : "svrun.ui_state/1"}
        </span>
      </div>

      <div className="decisions-list" role="list" aria-label="Decision cards">
        {decisions.length === 0 ? (
          <p className="empty small">
            No active decision cards. External <code>svrun mcp</code> agents, <code>--driver</code> clients, or X-origin alerts propose interactive cards here.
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
                      title="Proposed by external svrun mcp agent over live mailbox bridge"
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
        <span className="muted small mono ellipsis" title={ollamaUrl}>
          {ollamaUrl}
        </span>
        <span className="spacer" />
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
            Ask a natural-language question about the waveform or click <strong>Diagnose @ C1</strong>. Bounded <code>svrun.evidence/1</code> packets stay strictly local.
          </p>
        ) : (
          messages.map((m) => (
            <div key={m.id} className={`copilot-msg role-${m.role}`}>
              <div className="copilot-msg-head small">
                <span className="strong">{m.headline}</span>
                {m.model && <span className="muted mono">{m.model}</span>}
              </div>
              <pre className="copilot-msg-body">{m.detail}</pre>
              {m.citations.length > 0 && (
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
          ))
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
          placeholder="Ask Ollama about waveforms, X-origin, or drivers…"
          aria-label="Ask Ollama"
          value={prompt}
          disabled={aiLoading}
          onChange={(e) => setPrompt(e.target.value)}
        />
        <button type="submit" className="btn small" disabled={!prompt.trim() || aiLoading}>
          Ask
        </button>
      </form>
    </div>
  );
}
