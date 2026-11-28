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
});
