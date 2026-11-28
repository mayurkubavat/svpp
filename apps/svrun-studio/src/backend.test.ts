import { beforeEach, describe, expect, it } from "vitest";
import { backend, resetMockBackend } from "./backend";

describe("backend mock transport & svrun.ui_state/1", () => {
  beforeEach(() => {
    resetMockBackend("x-origin");
  });

  it("loads all three demos with expected 4-state waveform rows", async () => {
    for (const demo of ["x-origin", "counter", "tristate"] as const) {
      const ws = await backend.loadDemo(demo);
      expect(ws.demo_key).toBe(demo);
      const wave = await backend.getWaveformWindow();
      expect(wave.rows.length).toBeGreaterThan(0);
      if (demo === "tristate") {
        const bus = wave.rows.find((r) => r.name === "bus");
        expect(bus?.segments.some((s) => s.has_z)).toBe(true);
      }
    }
  });

  it("applies UiCommand updates, bumps revision, and fires live subscribers", async () => {
    const seen: number[] = [];
    const unsub = await backend.subscribeUiState((st) => seen.push(st.revision));
    const st0 = await backend.getUiState();
    const st1 = await backend.applyUiCommand({
      action: "focus_time",
      t_start: 10,
      t_end: 90,
      cursor_primary: 45,
      cursor_secondary: 25,
    });
    expect(st1.revision).toBeGreaterThan(st0.revision);
    expect(st1.viewport.t_start).toBe(10);
    expect(st1.viewport.cursor_primary).toBe(45);
    expect(seen).toContain(st1.revision);
    unsub();
  });

  it("resolves HITL decisions and runs diff_traces & Ollama workflows", async () => {
    const resolved = await backend.applyUiCommand({
      action: "resolve_decision",
      decision_id: 1,
      option_id: "focus_origin",
      note: "check reset branch",
    });
    expect(resolved.decisions[0].status).toEqual({
      state: "resolved",
      option_id: "focus_origin",
      note: "check reset branch",
    });

    const diffPkt = await backend.runDiffTraces("ref.vcd");
    expect(diffPkt.schema).toBe("svrun.evidence/1");
    expect(diffPkt.kind).toBe("diff_traces");

    const ai = await backend.askOllama("Why is data_out X?");
    expect(ai.citations.length).toBeGreaterThan(0);
    expect(ai.citations[0]).toMatch(/\.sv:\d+$/);
  });

  it("supports live simControl stepping, counterfactual runWhatIf, and MCP decision origin tagging", async () => {
    const resetWs = await backend.simControl("reset");
    expect(resetWs.sim_control.time).toBe(0);
    expect(resetWs.sim_control.finished).toBe(false);

    const steppedWs = await backend.simControl("step_time");
    expect(steppedWs.sim_control.time).toBeGreaterThan(0);

    const wi = await backend.runWhatIf(
      [{ path: "x_origin_pipe.stage1_q", value: "8'h00" }],
      20,
    );
    expect(wi.rolled_back).toBe(true);
    expect(wi.under_ai).toBe(true);
    expect(wi.changed_signals.some((d) => d.path === "x_origin_pipe.data_out")).toBe(true);

    const afterPropose = await backend.applyUiCommand({
      action: "propose_decision",
      _from_mcp: true,
      title: "MCP Proposal",
      summary: "Reset flop",
      options: [{ id: "ok", label: "OK", description: "Apply" }],
    });
    const ws = await backend.getWorkspaceSummary();
    const newId = afterPropose.decisions[afterPropose.decisions.length - 1].id;
    expect(ws.mcp_decision_ids).toContain(newId);
    expect(ws.mcp_bridge.commands_processed).toBe(1);
  });
});
