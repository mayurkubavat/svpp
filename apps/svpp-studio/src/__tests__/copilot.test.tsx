// Antigravity-Style SV++ Studio Copilot UI Contract Test Suite:
// Verifies empty HITL hiding + inline HITL card rendering, rich GFM Markdown + DV chips,
// collapsible tool-call cards, zero duplicate/stuck streaming bubbles, @mention / /slash
// composer autocomplete & chips, live model selector (VRAM + vision warning), and mode toggle.

import { fireEvent, render, screen, within } from "@testing-library/react";
import { beforeEach, describe, expect, it, vi } from "vitest";
import { resetMockBackend } from "../backend";
import { ProposalsCopilot } from "../components/ProposalsCopilot";
import { useStudioStore } from "../store/studioStore";
import type { CopilotMessage, OllamaStatusPayload, UiDecision } from "../types";

const MOCK_STATUS: OllamaStatusPayload = {
  checked: true,
  reachable: true,
  url: "http://127.0.0.1:11434",
  host: "127.0.0.1",
  port: 11434,
  models: ["qwen2.5-coder:7b", "gemma3:12b", "qwen2.5vl:7b"],
  model_infos: [
    {
      name: "qwen2.5-coder:7b",
      size_bytes: 4_700_000_000,
      parameter_size: "7.6B",
      quantization: "Q4_K_M",
      family: "qwen2",
      loaded_in_vram: true,
      context_length: 32768,
      capabilities: { tools: true, chat: true, vision: false, vision_only_warning: false },
    },
    {
      name: "gemma3:12b",
      size_bytes: 8_100_000_000,
      parameter_size: "12.2B",
      quantization: "Q4_K_M",
      family: "gemma3",
      loaded_in_vram: false,
      context_length: 32768,
      capabilities: { tools: false, chat: true, vision: false, vision_only_warning: false },
    },
    {
      name: "qwen2.5vl:7b",
      size_bytes: 6_000_000_000,
      parameter_size: "8.3B",
      quantization: "Q4_K_M",
      family: "qwen25vl",
      loaded_in_vram: false,
      context_length: 32768,
      capabilities: { tools: false, chat: true, vision: true, vision_only_warning: true },
    },
  ],
  fast_model: "gemma3:12b",
  coder_model: "qwen2.5-coder:7b",
  selected_model: "qwen2.5-coder:7b",
  active_model: "qwen2.5-coder:7b",
  error: null,
  checked_at_ms: 1700000000000,
};

describe("Antigravity-Style SV++ Studio Copilot UI", () => {
  beforeEach(() => {
    resetMockBackend("x-origin");
    useStudioStore.setState({
      copilotMessages: [],
      aiLoading: false,
      activeAiJobId: null,
      aiProgressLabel: null,
      copilotMetrics: null,
    });
  });

  it("hides HITL chrome when decisions is empty and renders inline HITL card when proposal arrives", () => {
    const onResolve = vi.fn();
    const onDismiss = vi.fn();

    const { rerender } = render(
      <ProposalsCopilot
        decisions={[]}
        messages={[]}
        ollamaUrl={MOCK_STATUS.url}
        ollamaStatus={MOCK_STATUS}
        aiLoading={false}
        c1={62}
        onResolveDecision={onResolve}
        onDismissDecision={onDismiss}
        onAskOllama={vi.fn()}
        onDiagnoseOllama={vi.fn()}
        onJumpSource={vi.fn()}
      />,
    );

    // Zero noisy empty HITL banner when 0 decisions exist.
    expect(screen.queryByText(/HITL Decisions/i)).not.toBeInTheDocument();
    expect(screen.queryByText(/No active decision cards/i)).not.toBeInTheDocument();
    expect(screen.queryByTestId("inline-hitl-cards")).not.toBeInTheDocument();

    // When an Ask-mode / MCP proposal arrives, render inline HITL approval card in chat stream.
    const proposal: UiDecision = {
      id: 7,
      title: "Approve simulation control: run_for",
      summary: "Copilot requested control_sim(run_for, 20) in Ask mode.",
      options: [{ id: "approve", label: "Approve & Execute", description: "Run +20t" }],
      status: { state: "pending" },
    };

    rerender(
      <ProposalsCopilot
        decisions={[proposal]}
        messages={[]}
        ollamaUrl={MOCK_STATUS.url}
        ollamaStatus={MOCK_STATUS}
        aiLoading={false}
        c1={62}
        onResolveDecision={onResolve}
        onDismissDecision={onDismiss}
        onAskOllama={vi.fn()}
        onDiagnoseOllama={vi.fn()}
        onJumpSource={vi.fn()}
      />,
    );

    expect(screen.getByTestId("inline-hitl-cards")).toBeInTheDocument();
    fireEvent.click(screen.getByRole("button", { name: /Approve & Execute/i }));
    expect(onResolve).toHaveBeenCalledWith(7, "approve", undefined);

    fireEvent.click(screen.getByRole("button", { name: "Dismiss" }));
    expect(onDismiss).toHaveBeenCalledWith(7);
  });

  it("renders rich GFM Markdown (no raw **asterisks**), copyable SV code blocks, and clickable DV chips", () => {
    const onJumpSource = vi.fn();
    const onJumpSignalTime = vi.fn();
    const onOpenCone = vi.fn();
    const onOpenWhatIf = vi.fn();

    const mdMsg: CopilotMessage = {
      id: "m-md",
      role: "assistant",
      headline: "Copilot (x_origin_pipe.data_out)",
      model: "qwen2.5-coder:7b",
      usedEvidence: true,
      detail: [
        "### Root Cause",
        "**stage1_q** stays X at stage1_q @ t=15 and demo/x_origin_pipe.sv:18.",
        "",
        "| Signal | Value |",
        "| --- | --- |",
        "| stage1_q | 8'hxx |",
        "",
        "```systemverilog",
        "if (!rst_n) stage1_q <= 8'h00;",
        "```",
      ].join("\n"),
      citations: ["demo/x_origin_pipe.sv:18"],
    };

    render(
      <ProposalsCopilot
        decisions={[]}
        messages={[mdMsg]}
        ollamaUrl={MOCK_STATUS.url}
        ollamaStatus={MOCK_STATUS}
        aiLoading={false}
        c1={62}
        knownSignals={["x_origin_pipe.stage1_q", "x_origin_pipe.data_out"]}
        onResolveDecision={vi.fn()}
        onDismissDecision={vi.fn()}
        onAskOllama={vi.fn()}
        onDiagnoseOllama={vi.fn()}
        onJumpSource={onJumpSource}
        onJumpSignalTime={onJumpSignalTime}
        onOpenCone={onOpenCone}
        onOpenWhatIf={onOpenWhatIf}
      />,
    );

    // Zero raw markdown asterisks in rendered DOM text!
    expect(screen.getByTestId("proposals-copilot").textContent).not.toContain("**stage1_q**");
    expect(screen.getByText("Root Cause")).toBeInTheDocument();
    expect(screen.getByRole("table")).toBeInTheDocument();

    // Fenced SystemVerilog code block with Copy button.
    const codeBlock = screen.getByTestId("md-code-block");
    expect(codeBlock).toHaveTextContent("if (!rst_n) stage1_q <= 8'h00;");
    const copyBtn = within(codeBlock).getByRole("button", { name: "Copy code" });
    fireEvent.click(copyBtn);
    expect(copyBtn).toHaveTextContent("Copied");

    // Clickable inline DV chips (`stage1_q @ t=15` and `demo/x_origin_pipe.sv:18`).
    fireEvent.click(screen.getByTestId("dv-signal-chip"));
    expect(onJumpSignalTime).toHaveBeenCalledWith("x_origin_pipe.stage1_q", 15);
    fireEvent.click(screen.getByTestId("dv-file-chip"));
    expect(onJumpSource).toHaveBeenCalledWith("demo/x_origin_pipe.sv", 18);

    // Follow-up action chips (`Open Causal Cone`, `Jump C1`, `What-If`).
    fireEvent.click(screen.getByRole("button", { name: "Open Causal Cone" }));
    expect(onOpenCone).toHaveBeenCalled();
    fireEvent.click(screen.getByRole("button", { name: "What-If" }));
    expect(onOpenWhatIf).toHaveBeenCalled();
  });

  it("renders collapsible Antigravity-style tool-call cards that expand and collapse on click", () => {
    const toolMsg: CopilotMessage = {
      id: "m-tool",
      role: "assistant",
      headline: "Copilot",
      detail: "Done tracing.",
      usedEvidence: true,
      citations: [],
      toolCalls: [
        {
          call_id: "c1",
          tool: "find_x_origin",
          arguments_json: JSON.stringify({ signal: "x_origin_pipe.data_out", time: 62 }),
          status: "done",
          ok: true,
          summary: "3 drivers · origin stage1_q @ t=15",
          output_json: '{"schema":"svpp.evidence/1","x_origin_signal":"x_origin_pipe.stage1_q"}',
          evidence_json: '{"schema":"svpp.evidence/1","x_origin_signal":"x_origin_pipe.stage1_q"}',
        },
      ],
    };

    render(
      <ProposalsCopilot
        decisions={[]}
        messages={[toolMsg]}
        ollamaUrl={MOCK_STATUS.url}
        ollamaStatus={MOCK_STATUS}
        aiLoading={false}
        c1={62}
        onResolveDecision={vi.fn()}
        onDismissDecision={vi.fn()}
        onAskOllama={vi.fn()}
        onDiagnoseOllama={vi.fn()}
        onJumpSource={vi.fn()}
      />,
    );

    const card = screen.getByTestId("tool-call-card-c1");
    expect(card).toHaveTextContent("find_x_origin(data_out, t=62)");
    expect(card).toHaveTextContent("3 drivers · origin stage1_q @ t=15");
    expect(screen.queryByTestId("tool-call-detail-c1")).not.toBeInTheDocument();

    // Expand on click.
    fireEvent.click(within(card).getByRole("button"));
    const detail = screen.getByTestId("tool-call-detail-c1");
    expect(detail).toHaveTextContent("svpp.evidence/1");
    expect(detail).toHaveTextContent("x_origin_pipe.stage1_q");

    // Collapse on second click.
    fireEvent.click(within(card).getByRole("button"));
    expect(screen.queryByTestId("tool-call-detail-c1")).not.toBeInTheDocument();
  });

  it("maintains zero duplicate or stuck streaming bubbles across sequential SSE turns", async () => {
    const st = useStudioStore.getState();

    // Turn 1: SSE running -> tool -> token -> done (even if running event arrives twice!).
    await st.handleOllamaJob({
      job_id: "ai-1",
      thread_id: "thread-1",
      status: "running",
      mode: "ask",
      intent: "pending",
      used_evidence: false,
      model: "qwen2.5-coder:7b",
      headline: "Thinking…",
      detail: "",
      partial_text: "",
      citations: [],
      error: null,
      cancelled: false,
      updated_at_ms: 1,
    });
    st.handleCopilotToolStart({
      job_id: "ai-1",
      thread_id: "thread-1",
      call_id: "tc-1",
      tool: "find_x_origin",
      arguments_json: '{"signal":"x_origin_pipe.data_out"}',
    });
    st.handleCopilotToken({
      job_id: "ai-1",
      thread_id: "thread-1",
      delta: "Stage1 ",
      accumulated_len: 7,
    });
    expect(useStudioStore.getState().copilotMessages.filter((m) => m.streaming)).toHaveLength(1);

    await st.handleCopilotDone({
      job_id: "ai-1",
      thread_id: "thread-1",
      status: "completed",
      mode: "ask",
      intent: "x_origin_debug",
      used_evidence: false,
      model: "qwen2.5-coder:7b",
      headline: "Copilot",
      detail: "Stage1 omitted from reset.",
      partial_text: "Stage1 omitted from reset.",
      citations: [],
      error: null,
      cancelled: false,
      updated_at_ms: 2,
    });

    // Turn 2: running -> cancelled.
    await st.handleOllamaJob({
      job_id: "ai-2",
      thread_id: "thread-1",
      status: "running",
      mode: "ask",
      intent: "pending",
      used_evidence: false,
      model: "qwen2.5-coder:7b",
      headline: "Thinking…",
      detail: "",
      partial_text: "",
      citations: [],
      error: null,
      cancelled: false,
      updated_at_ms: 3,
    });
    await st.cancelOllama();

    const finalMsgs = useStudioStore.getState().copilotMessages;
    expect(finalMsgs).toHaveLength(2);
    expect(finalMsgs.filter((m) => m.streaming)).toHaveLength(0);
    expect(finalMsgs[0].detail).toBe("Stage1 omitted from reset.");
    expect(finalMsgs[1].cancelled).toBe(true);
  });

  it("supports @mention autocomplete chips, /slash commands, live model picker, vision warning, and mode toggle", () => {
    const onAsk = vi.fn();
    const onSelectModel = vi.fn();
    const onModeChange = vi.fn();
    const onCompact = vi.fn();

    const { rerender } = render(
      <ProposalsCopilot
        decisions={[]}
        messages={[]}
        ollamaUrl={MOCK_STATUS.url}
        ollamaStatus={MOCK_STATUS}
        aiLoading={false}
        c1={62}
        knownSignals={["x_origin_pipe.stage1_q", "x_origin_pipe.data_out"]}
        sourceFiles={["demo/x_origin_pipe.sv"]}
        settings={{
          mode: "agent",
          keep_alive: "60m",
          custom_instructions: "",
          selected_model: "qwen2.5-coder:7b",
        }}
        metrics={{
          prompt_eval_count: 96,
          prompt_eval_duration_ns: 45_000_000,
          eval_count: 64,
          eval_duration_ns: 120_000_000,
          context_length: 32768,
          context_pct: 14,
          prompt_eval_ms: 45,
          kv_cache_likely_hit: true,
          auto_compact_recommended: false,
        }}
        onResolveDecision={vi.fn()}
        onDismissDecision={vi.fn()}
        onAskOllama={onAsk}
        onDiagnoseOllama={vi.fn()}
        onSelectModel={onSelectModel}
        onModeChange={onModeChange}
        onCompactThread={onCompact}
        onJumpSource={vi.fn()}
      />,
    );

    // KV-cache telemetry pill renders `14% · KV hit` and VRAM dot is visible for loaded model.
    expect(screen.getByTestId("copilot-kv-pill")).toHaveTextContent("14% · KV hit");
    expect(screen.getByTestId("vram-loaded-dot")).toBeInTheDocument();

    // Type `@` -> autocomplete popover appears -> insert `@C1` chip -> submit prompt.
    const input = screen.getByLabelText("Ask Ollama");
    fireEvent.change(input, { target: { value: "Inspect @C" } });
    expect(screen.getByTestId("mention-popover")).toBeInTheDocument();
    fireEvent.click(within(screen.getByTestId("mention-popover")).getByText("@C1"));
    expect(screen.getByTestId("composer-mention-chips")).toHaveTextContent("@C1");

    fireEvent.change(input, { target: { value: "Inspect why output is X" } });
    fireEvent.click(screen.getByTestId("copilot-send-btn"));
    expect(onAsk).toHaveBeenCalledWith("Inspect why output is X", ["@C1"]);

    // Type `/comp` -> slash autocomplete popover -> execute `/compact`.
    fireEvent.change(input, { target: { value: "/comp" } });
    expect(screen.getByTestId("slash-popover")).toBeInTheDocument();
    fireEvent.click(within(screen.getByTestId("slash-popover")).getByText("/compact"));
    expect(onCompact).toHaveBeenCalledTimes(1);

    // Live model picker & Agent/Ask mode switching.
    const picker = screen.getByTestId("copilot-model-picker") as HTMLSelectElement;
    fireEvent.change(picker, { target: { value: "qwen2.5vl:7b" } });
    expect(onSelectModel).toHaveBeenCalledWith("qwen2.5vl:7b");

    fireEvent.click(screen.getByTestId("mode-btn-ask"));
    expect(onModeChange).toHaveBeenCalledWith("ask");

    // Vision-only model warning appears when qwen2.5vl:7b is active in Agent mode.
    rerender(
      <ProposalsCopilot
        decisions={[]}
        messages={[]}
        ollamaUrl={MOCK_STATUS.url}
        ollamaStatus={{ ...MOCK_STATUS, selected_model: "qwen2.5vl:7b", active_model: "qwen2.5vl:7b" }}
        aiLoading={false}
        c1={62}
        settings={{
          mode: "agent",
          keep_alive: "60m",
          custom_instructions: "",
          selected_model: "qwen2.5vl:7b",
        }}
        onResolveDecision={vi.fn()}
        onDismissDecision={vi.fn()}
        onAskOllama={onAsk}
        onDiagnoseOllama={vi.fn()}
        onJumpSource={vi.fn()}
      />,
    );
    expect(screen.getByTestId("vision-model-warning")).toBeInTheDocument();
  });
});
