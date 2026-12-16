import { render, screen } from "@testing-library/react";
import { afterEach, beforeEach, describe, expect, it, vi } from "vitest";
import { backend, resetMockBackend } from "../backend";
import { invoke, invokeEndpoint } from "../backend/rpcTransport";
import { BreakpointsPanel } from "../components/BreakpointsPanel";
import { WhatIfDrawer } from "../components/WhatIfDrawer";
import { useStudioStore } from "../store/studioStore";
import type { ForceActionResponse } from "../types";

const state = useStudioStore.getState;
const signal = "x_origin_pipe.stage1_q";

beforeEach(async () => {
  resetMockBackend();
  useStudioStore.setState(useStudioStore.getInitialState(), true);
  await state().refreshAll();
});
afterEach(() => {
  vi.restoreAllMocks();
  vi.unstubAllGlobals();
});

describe("SVPP-FORCE", () => {
  it("disables both sets of live controls on an offline waveform", async () => {
    const ws = state().workspace!;
    useStudioStore.setState({ workspace: { ...ws, sim_control: { ...ws.sim_control, available: false } } });
    const force = vi.spyOn(backend, "forceSignal");
    await state().forceSignal(signal, "8'h42");
    expect(force).not.toHaveBeenCalled();
    expect(state().errorMessage).toMatch(/live simul/i);
    const props = { simAvailable: false, signals: ws.scopes.flatMap(s => s.signals),
      onForceSignal: vi.fn(), onReleaseSignal: vi.fn(), onDepositSignal: vi.fn() };
    render(<BreakpointsPanel {...props} activeForces={[]} breakpoints={[]} sourceFiles={[]}
      onToggleBreakpoint={vi.fn()} onDeleteBreakpoint={vi.fn()} onAddBreakpoint={vi.fn()} onJumpSource={vi.fn()} />);
    render(<WhatIfDrawer {...props} open initialTab="force" simFinished initialSignal={signal}
      defaultStartTime={0} onRun={vi.fn()} onClose={vi.fn()} onJumpSignal={vi.fn()} result={null} loading={false} />);
    for (const id of ["bp-force-apply", "bp-deposit-apply", "drawer-apply-force",
      "drawer-apply-deposit", "drawer-apply-release"]) expect(screen.getByTestId(id)).toBeDisabled();
  });

  it("adopts live force rows on steps even when the count stays constant", async () => {
    await state().forceSignal(signal, "8'h01");
    const original = state().workspace!;
    const live = [{ path: "x_origin_pipe.stage2_q", kind: "force" as const,
      value: "8'hff", applied_at_time: null }];
    const updated = { ...original, sim_control: { ...original.sim_control, active_forces: live } };
    vi.spyOn(backend, "simControl").mockResolvedValueOnce(updated);
    await state().simControl("step_time");
    expect(state().activeForces).toEqual(live);
    render(<BreakpointsPanel signals={[]} activeForces={state().activeForces} breakpoints={[]} sourceFiles={[]}
      onToggleBreakpoint={vi.fn()} onDeleteBreakpoint={vi.fn()} onAddBreakpoint={vi.fn()} onJumpSource={vi.fn()}
      onForceSignal={vi.fn()} onDepositSignal={vi.fn()} onReleaseSignal={vi.fn()} />);
    expect(screen.getByTestId("active-force-x_origin_pipe.stage2_q")).toHaveTextContent("Unavailable");
    const released = { ...original, sim_control: { ...original.sim_control, active_forces: [], forced_count: 0 } };
    vi.spyOn(backend, "getWorkspaceSummary").mockResolvedValue(released);
    await state().refreshAll();
    expect(state().activeForces).toEqual([]);
  });

  it("rejects unknown signals, malformed input and offline operations in preview", async () => {
    await expect(backend.forceSignal("absent", "1")).rejects.toThrow(/signal/i);
    await expect(backend.depositSignal(signal, "8'hQ00")).rejects.toThrow(/literal/i);
    await expect(backend.releaseSignal(signal)).rejects.toThrow(/no active force/i);
    await backend.loadFile("counter.vcd");
    await expect(backend.forceSignal(signal, "1")).rejects.toThrow(/live simul/i);
    expect((await backend.getWorkspaceSummary()).sim_control.forced_count).toBe(0);
  });

  it("keeps the last confirmed force and clears the success banner on rejection", async () => {
    await state().forceSignal(signal, "8'h42");
    const before = state().activeForces;
    expect(before).toHaveLength(1);
    vi.spyOn(backend, "forceSignal").mockRejectedValue(new Error("Invalid literal"));
    await state().forceSignal(signal, "8'hZZQ");
    expect(state()).toMatchObject({ activeForces: before, statusMessage: null });
    expect(state().errorMessage).toContain("Invalid literal");
    vi.spyOn(backend, "releaseSignal").mockResolvedValue({ ok: false } as ForceActionResponse);
    await state().releaseSignal(signal);
    expect(state()).toMatchObject({ activeForces: before, statusMessage: null });
    expect(state().errorMessage).toBeTruthy();
  });

  it("ignores a force response that arrives after switching projects", async () => {
    let finish!: (result: ForceActionResponse) => void;
    const receipt = await backend.forceSignal(signal, "8'hff");
    vi.spyOn(backend, "forceSignal").mockReturnValueOnce(new Promise(resolve => { finish = resolve; }));
    const pending = state().forceSignal(signal, "8'hff");
    await state().loadDemo("counter");
    finish(receipt);
    await pending;
    expect(state().activeForces).toEqual([]);
    expect(state().statusMessage).not.toContain("Forced");
  });

  it.each(["reset", "rewind", "reload"] as const)("clears forces after %s", async (action) => {
    await state().forceSignal(signal, "8'hff");
    expect(state().activeForces).toHaveLength(1);
    if (action === "rewind") await state().rewindToTime(3);
    else if (action === "reset") await state().simControl("reset");
    else await state().reloadWorkspace();
    expect(state().activeForces).toEqual([]);
    await state().depositSignal(signal, "8'h12");
    expect(state().activeForces).toEqual([]);
  });
});

describe("SVPP-REPLAY and SVPP-INDEX", () => {
  it("loads the chosen folder and surfaces host errors without replacing the workspace", async () => {
    vi.spyOn(backend, "pickNativeFolder").mockResolvedValue("/design");
    const open = vi.spyOn(backend, "openFolder");
    await state().pickAndLoadFolder(75);
    expect(open).toHaveBeenCalledWith("/design", 75);
    const previous = state().workspace;
    expect(previous?.source_path).toBe("/design");
    open.mockRejectedValueOnce(new Error("Cannot read /design/missing.sv"));
    await state().pickAndLoadFolder();
    expect(state().errorMessage).toContain("missing.sv");
    expect(state().statusMessage).toBeNull();
    expect(state().workspace).toBe(previous);
    expect(state().simBusy).toBe(false);
  });

  it("rereads the same selected package and outline on reload and drops stale trace links", async () => {
    const file = "/design/a.sv";
    const ws = { ...state().workspace!, source_files: [file, "/design/top.sv"],
      focused_source: { file: "/design/top.sv", line: 1 }, sim_stdout: "value=8" };
    await state().runTraceLoads(signal, 50);
    expect(state().lastCodeTrace).toBeTruthy();
    useStudioStore.setState({ sourcePath: file, sourceText: "parameter int VALUE = 7;", sourceLine: 3 });
    vi.spyOn(backend, "reloadWorkspace").mockResolvedValue(ws);
    vi.spyOn(backend, "getSourceFile").mockResolvedValue({ path: file, text: "\n\nparameter int VALUE = 8;" });
    const outline = { ...await backend.getSourceOutline(), attached_root: "/design" };
    vi.spyOn(backend, "getSourceOutline").mockResolvedValue(outline);
    await state().reloadWorkspace();
    expect(state()).toMatchObject({ sourcePath: file, sourceLine: 3, sourceOutline: outline,
      lastCodeTrace: null, lastActiveLoads: null, workspace: { sim_stdout: "value=8" } });
    expect(state().sourceText).toContain("VALUE = 8");
  });

  it("refreshes selected source when a remote reload changes only the source revision", async () => {
    const file = "/design/a.sv";
    const original = { ...state().workspace!, source_files: [file, "/design/top.sv"],
      focused_source: { file: "/design/top.sv", line: 1 }, source_revision: 4 };
    useStudioStore.setState({ workspace: original, sourcePath: file, sourceLine: 3,
      sourceText: "parameter int VALUE = 7;" });
    const changed = { ...original, source_revision: 5,
      ui_state: { ...original.ui_state, revision: original.ui_state.revision + 1 } };
    vi.spyOn(backend, "getWorkspaceSummary").mockResolvedValue(changed);
    const read = vi.spyOn(backend, "getSourceFile").mockResolvedValue({
      path: file, text: "\n\nparameter int VALUE = 8;" });
    await state().handleLiveUiState(changed.ui_state);
    expect(read).toHaveBeenCalledWith(file);
    expect(state().sourceText).toContain("VALUE = 8");
    expect(state().sourceLine).toBe(3);
    await state().refreshAll();
    expect(read).toHaveBeenCalledTimes(1);
  });

  it("does not reapply an old reload or outline after another project opens", async () => {
    const ws = state().workspace!;
    const outline = await backend.getSourceOutline();
    let reload!: (result: typeof ws) => void;
    let resolveOutline!: (result: typeof outline) => void;
    vi.spyOn(backend, "reloadWorkspace").mockReturnValueOnce(new Promise(resolve => { reload = resolve; }));
    vi.spyOn(backend, "getSourceOutline").mockReturnValueOnce(new Promise(resolve => { resolveOutline = resolve; }));
    const pending = [state().reloadWorkspace(), state().refreshSourceOutline()];
    await state().loadDemo("counter");
    reload(ws);
    resolveOutline(outline);
    await Promise.all(pending);
    expect(state().workspace?.demo_key).toBe("counter");
    expect(state().sourceOutline?.files[0].path).toMatch(/sync_counter/);
  });

  it("discards source and pending trace data when a reload removes all sources", async () => {
    const oldTrace = await backend.traceActiveLoads(signal, 50);
    let done!: (result: typeof oldTrace) => void;
    vi.spyOn(backend, "traceActiveLoads").mockReturnValueOnce(new Promise(resolve => { done = resolve; }));
    const pending = state().runTraceLoads(signal, 50);
    vi.spyOn(backend, "reloadWorkspace").mockResolvedValue({ ...state().workspace!, source_files: [] });
    const read = vi.spyOn(backend, "getSourceFile");
    await state().reloadWorkspace();
    done(oldTrace);
    await pending;
    expect(read).not.toHaveBeenCalled();
    expect(state()).toMatchObject({ sourcePath: null, sourceText: "", lastCodeTrace: null, lastActiveLoads: null });
  });

  it("preserves source and outline on picker cancellation or failed attachment", async () => {
    const before = state();
    const attach = vi.spyOn(backend, "attachSources");
    vi.spyOn(backend, "pickNativeFile").mockResolvedValue(null);
    await state().attachSources(undefined, "file");
    expect(attach).not.toHaveBeenCalled();
    expect(state().statusMessage).toMatch(/canceled/i);
    attach.mockRejectedValue(new Error("Missing /tmp/bad child.sv"));
    await state().attachSources("files.f", "file");
    expect(state().statusMessage).toBeNull();
    expect(state().errorMessage).toContain("bad child.sv");
    expect(state().sourceText).toBe(before.sourceText);
    expect(state().sourceOutline).toBe(before.sourceOutline);
  });

  it("replaces a missing focus with a member of the new attachment", async () => {
    const path = "/tmp/new top.sv";
    const files = Array.from({ length: 401 }, (_, i) => i ? "file" + i + ".sv" : path);
    vi.spyOn(backend, "attachSources").mockResolvedValue({ ...state().workspace!, source_files: files });
    const read = vi.spyOn(backend, "getSourceFile").mockResolvedValue({ path, text: "module top; endmodule" });
    await state().attachSources("files.f", "file");
    expect(read).toHaveBeenCalledWith(path);
    expect(state().statusMessage).toContain("401");
    expect(state().sourcePath).toBe(path);
  });
});

describe("HTTP host diagnostics", () => {
  it("includes JSON and plain text reasons on failed RPC and endpoint calls", async () => {
    vi.stubGlobal("fetch", vi.fn()
      .mockResolvedValueOnce(Response.json({ error: "Missing nested list.f" }, { status: 400 }))
      .mockResolvedValueOnce(new Response("Unknown signal top.x", { status: 400 }))
      .mockResolvedValueOnce(new Response("<html>proxy error</html>", { status: 502 })));
    await expect(invoke("attach_sources")).rejects.toThrow("Missing nested list.f");
    await expect(invokeEndpoint("/rpc/force", {})).rejects.toThrow("Unknown signal top.x");
    await expect(invoke("reload_workspace")).rejects.toThrow(/failed \(502\)$/);
  });
});
