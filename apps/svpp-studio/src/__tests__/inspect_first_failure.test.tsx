import { act, fireEvent, render, screen, waitFor } from "@testing-library/react";
import { afterEach, beforeEach, describe, expect, it, vi } from "vitest";
import { App } from "../App";
import { backend, resetMockBackend } from "../backend";
import { AssertionsPanel } from "../components/AssertionsPanel";
import { useStudioStore } from "../store/studioStore";
import type { AssertionSummary, AssertionsReportPayload } from "../types";

const state = useStudioStore.getState;
const file = "demo/x_origin_pipe.sv";
const failure = (t: number | null, loc: string | null = file + ":12"): AssertionSummary => ({
  id: "id-" + t, label: "check_" + t, kind: "assert", status: "FAIL",
  pass_count: 1, fail_count: 1, vacuous_count: 0, cover_count: 0,
  first_fail_time: t, first_hit_time: 1, loc, message: "failed",
});
const report = (...items: AssertionSummary[]): AssertionsReportPayload => ({
  failed: items.length, passed: 0, covered: 0, vacuous: 0, items,
});

describe("SVPP-FOCUS / inspect first failure", () => {
  beforeEach(async () => {
    resetMockBackend();
    useStudioStore.setState(useStudioStore.getInitialState(), true);
    await state().refreshAll();
  });
  afterEach(() => vi.restoreAllMocks());

  it("uses the earliest failure even at tick zero, preserving C2 and selecting the exact line", async () => {
    await state().focusTime(70, 100, 87, 90);
    useStudioStore.setState({ assertionsReport: report(failure(92), failure(0, file + ":17")) });
    await state().inspectFailure();
    expect(state().workspace?.ui_state.viewport).toMatchObject({ cursor_primary: 0, cursor_secondary: 90 });
    expect(state()).toMatchObject({ sourcePath: file, sourceLine: 17, activeDockPanel: "source" });
    // The live backend can echo an unchanged source focus after a cursor move.
    await state().refreshAll();
    expect(state().sourceLine).toBe(17);
  });

  it("keeps the earliest message, location and tick together for duplicate labels", async () => {
    const late = { ...failure(49, file + ":12"), label: "counter", message: "late failure" };
    const early = { ...failure(19, file + ":21"), label: "counter", message: "first mismatch" };
    useStudioStore.setState({ assertionsReport: report(late, early) });
    await state().inspectFailure();
    expect(state().workspace?.ui_state.viewport.cursor_primary).toBe(19);
    expect(state().sourceLine).toBe(21);
    expect(state().statusMessage).toContain("first mismatch");
    expect(state().statusMessage).not.toContain("late failure");
  });

  it("separates unevaluated checks from real passes, including zero-event legacy rows", () => {
    const idle = {
      ...failure(null), label: "idle", status: "UNEVALUATED", pass_count: 0, fail_count: 0,
      first_hit_time: null, message: "",
    } as const;
    const legacy = { ...idle, id: "legacy", label: "legacy", status: "PASS" } as const;
    const pass = { ...legacy, id: "ok", label: "ok", pass_count: 1, first_hit_time: 0 };
    const checks = { ...report(), passed: 1, items: [idle, legacy, pass] };
    render(<AssertionsPanel report={checks} onRefresh={vi.fn()} onJumpTime={vi.fn()} />);
    expect(screen.getByTestId("assertion-row-idle")).toHaveTextContent("UNEVALUATED");
    expect(screen.getByTestId("assertion-row-legacy")).toHaveTextContent("UNEVALUATED");
    expect(screen.getByTestId("assertion-row-ok")).toHaveTextContent("PASS");
    const filter = screen.getByTestId("assertions-status-filter");
    fireEvent.change(filter, { target: { value: "PASS" } });
    expect(screen.queryByTestId("assertion-row-legacy")).not.toBeInTheDocument();
    fireEvent.change(filter, { target: { value: "UNEVALUATED" } });
    expect(screen.getByTestId("assertion-row-idle")).toBeInTheDocument();
    expect(screen.getByTestId("assertion-row-legacy")).toBeInTheDocument();
    expect(screen.queryByTestId("assertion-row-ok")).not.toBeInTheDocument();
    expect(screen.queryByTestId("assertion-jump-idle")).not.toBeInTheDocument();
  });

  it("offers one action on the toolbar without opening svAssert first", async () => {
    vi.spyOn(backend, "getAssertions").mockResolvedValue(report(failure(31)));
    render(<App />);
    fireEvent.click(await screen.findByTestId("tb-inspect-failure", {}, { timeout: 2000 }));
    await waitFor(() => expect(state().activeDockPanel).toBe("source"), { timeout: 2000 });
    expect(state().sourceLine).toBe(12);
    expect(state().workspace?.ui_state.viewport.cursor_primary).toBe(31);
  });

  it("supports Enter on a selected failure without hijacking nested button keys", () => {
    const onInspect = vi.fn();
    const selected = failure(23);
    const onJumpTime = vi.fn();
    render(<AssertionsPanel report={report(failure(31), selected)} onRefresh={vi.fn()}
      onJumpTime={onJumpTime} onInspect={onInspect} />);
    const panel = screen.getByTestId("assertions-panel");
    fireEvent.keyDown(panel, { key: "ArrowDown" });
    fireEvent.keyDown(panel, { key: "Enter" });
    expect(onInspect).toHaveBeenCalledWith(selected);
    fireEvent.keyDown(screen.getByRole("button", { name: "Refresh assertions" }), { key: "Enter" });
    expect(onInspect).toHaveBeenCalledTimes(1);
    fireEvent.click(screen.getByTestId("assertion-jump-check_23"));
    expect(onJumpTime).toHaveBeenCalledWith(23, "check_23");
    fireEvent.click(screen.getByRole("button", { name: "Inspect first failure" }));
    expect(onInspect).toHaveBeenLastCalledWith();
  });

  it("never asks for an unrelated or unloaded file when a failure has no usable source", async () => {
    const read = vi.spyOn(backend, "getSourceFile");
    useStudioStore.setState({ assertionsReport: report(failure(31, "another.sv:12")) });
    await state().inspectFailure();
    expect(state().workspace?.ui_state.viewport.cursor_primary).toBe(31);
    expect(state().statusMessage).toMatch(/source unavailable/i);
    expect(state().activeDockPanel).toBe("waveform");
    expect(read).not.toHaveBeenCalled();
  });

  it("does not substitute a first hit when the failure timestamp is missing", async () => {
    const move = vi.spyOn(backend, "applyUiCommand");
    useStudioStore.setState({ assertionsReport: report(failure(null)) });
    await state().inspectFailure();
    expect(move).not.toHaveBeenCalled();
    expect(state().statusMessage).toMatch(/failure time/i);
  });

  it("ignores old assertion responses after loading a different project", async () => {
    let finish!: (r: AssertionsReportPayload) => void;
    vi.spyOn(backend, "getAssertions")
      .mockReturnValueOnce(new Promise((resolve) => { finish = resolve; }))
      .mockResolvedValue(report());
    const pending = state().refreshAssertions();
    await state().loadDemo("counter");
    finish(report(failure(22)));
    await pending;
    expect(state().assertionsReport?.failed).toBe(0);
    expect(state().workspace?.demo_key).toBe("counter");
  });

  it("rejects an old source response even when two runs use the same path", async () => {
    let finish!: (source: { path: string; text: string }) => void;
    const read = vi.spyOn(backend, "getSourceFile")
      .mockReturnValueOnce(new Promise(resolve => { finish = resolve; }));
    useStudioStore.setState({ assertionsReport: report(failure(13)) });
    const pending = state().inspectFailure();
    await waitFor(() => expect(read).toHaveBeenCalled());
    await state().loadDemo("x-origin");
    finish({ path: file, text: "outdated\n".repeat(20) });
    await pending;
    expect(state().sourceText).not.toContain("outdated");
    expect(state().sourceLine).not.toBe(12);
  });

  it("refreshes the verdict after reset and ignores rows retained by a previous view", async () => {
    const old = failure(9);
    useStudioStore.setState({ assertionsReport: report(old) });
    vi.spyOn(backend, "getAssertions").mockResolvedValue(report());
    await state().simControl("reset");
    expect(state().assertionsReport?.failed).toBe(0);
    const move = vi.spyOn(backend, "applyUiCommand");
    await state().inspectFailure(old);
    expect(move).not.toHaveBeenCalled();
  });

  it("retains C1 but refuses to display a mislabeled source response", async () => {
    vi.spyOn(backend, "getSourceFile").mockResolvedValue({ path: "wrong.sv", text: "bad\n".repeat(50) });
    useStudioStore.setState({ assertionsReport: report(failure(19)) });
    await state().inspectFailure();
    expect(state().workspace?.ui_state.viewport.cursor_primary).toBe(19);
    expect(state().sourcePath).toBe(file);
    expect(state().statusMessage).toMatch(/source unavailable/i);
  });

  it("distinguishes a paused step from a finished run", async () => {
    const ws = await backend.getWorkspaceSummary();
    const sim = { ...ws.sim_control, finished: false, stop_reason: "step_complete" };
    vi.spyOn(backend, "getWorkspaceSummary").mockResolvedValue({ ...ws, sim_control: sim });
    render(<App />);
    await waitFor(() => expect(screen.getByTestId("sim-clock-pill")).toHaveTextContent(/paused/i),
      { timeout: 2000 });
    expect(screen.getByTestId("sim-clock-pill")).toHaveAttribute("title", expect.stringMatching(/Run to End/));
    act(() => useStudioStore.setState({ workspace: { ...ws, sim_control: { ...sim, finished: true } } }));
    expect(screen.getByTestId("sim-clock-pill")).not.toHaveTextContent(/paused/i);
  });

  it("marks a capped run incomplete even if it has no failing assertions", async () => {
    const ws = await backend.getWorkspaceSummary();
    vi.spyOn(backend, "getWorkspaceSummary").mockResolvedValue({
      ...ws, sim_control: { ...ws.sim_control, finished: false, stop_reason: "time_limit" },
    });
    vi.spyOn(backend, "getAssertions").mockResolvedValue(report());
    render(<App />);
    await waitFor(() => expect(screen.getByTestId("sim-clock-pill")).toHaveTextContent(/incomplete.*time limit/i),
      { timeout: 2000 });
    expect(screen.queryByTestId("tb-inspect-failure")).not.toBeInTheDocument();
  });
});
