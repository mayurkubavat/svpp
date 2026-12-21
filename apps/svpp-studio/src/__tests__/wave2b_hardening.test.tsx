/**
 * Wave 2B regression test suite verifying:
 * 1. Deferred-revocation Blob download helper (`downloadBlobFile`).
 * 2. Mid-drag unmount listener cleanup in `DesignTree` and `TraceView` (`useWindowDrag`).
 * 3. React StrictMode / early-unmount `subscribeStudioEvents` race & rejection safety in `App`.
 * 4. Deduplicated AI fallback poller re-entrancy guard and teardown (`startAiFallbackPoller` / `stopAiFallbackPoller`).
 * 5. `SourceView` `focusLine` same-file updates (no stale closure in context menu or editor recreation).
 */

import { afterEach, beforeEach, describe, expect, it, vi } from "vitest";
import { EditorView } from "@codemirror/view";
import { act, fireEvent, render, screen } from "@testing-library/react";
import { App } from "../App";
import { backend, resetMockBackend, type UnlistenFn } from "../backend";
import { DesignTree } from "../components/DesignTree";
import { SourceView } from "../components/SourceView";
import { TraceView } from "../components/TraceView";
import { createMockWaveformWindow, createMockWorkspace } from "../mockData";
import {
  startAiFallbackPoller,
  stopAiFallbackPoller,
  useStudioStore,
} from "../store/studioStore";
import type { OllamaJobStatus } from "../types";
import { downloadBlobFile } from "../utils/download";

describe("Wave 2B Workbench UI hardening & regression tests", () => {
  beforeEach(() => {
    window.localStorage.clear();
    resetMockBackend("x-origin");
  });

  afterEach(() => {
    stopAiFallbackPoller();
    vi.useRealTimers();
    vi.restoreAllMocks();
  });

  it("defers URL.revokeObjectURL by 1000ms in downloadBlobFile for Safari/WebKit safety", () => {
    vi.useFakeTimers();
    const origCreate = Object.getOwnPropertyDescriptor(URL, "createObjectURL");
    const origRevoke = Object.getOwnPropertyDescriptor(URL, "revokeObjectURL");
    const createUrlSpy = vi.fn().mockReturnValue("blob:svpp-test-url");
    const revokeUrlSpy = vi.fn();
    Object.defineProperty(URL, "createObjectURL", { configurable: true, writable: true, value: createUrlSpy });
    Object.defineProperty(URL, "revokeObjectURL", { configurable: true, writable: true, value: revokeUrlSpy });
    const clickSpy = vi
      .spyOn(HTMLAnchorElement.prototype, "click")
      .mockImplementation(() => {});

    try {
      const ok = downloadBlobFile('{"schema":"svpp.wave_layout/1"}', "waveform.svppw", "application/json");
      expect(ok).toBe(true);
      expect(createUrlSpy).toHaveBeenCalledTimes(1);
      expect(clickSpy).toHaveBeenCalledTimes(1);
      // Must NOT revoke synchronously so Safari/WebKit can finish consuming the blob URL.
      expect(revokeUrlSpy).not.toHaveBeenCalled();

      vi.advanceTimersByTime(999);
      expect(revokeUrlSpy).not.toHaveBeenCalled();

      vi.advanceTimersByTime(1);
      expect(revokeUrlSpy).toHaveBeenCalledTimes(1);
      expect(revokeUrlSpy).toHaveBeenCalledWith("blob:svpp-test-url");
    } finally {
      if (origCreate) Object.defineProperty(URL, "createObjectURL", origCreate);
      else delete (URL as unknown as Record<string, unknown>).createObjectURL;
      if (origRevoke) Object.defineProperty(URL, "revokeObjectURL", origRevoke);
      else delete (URL as unknown as Record<string, unknown>).revokeObjectURL;
    }
  });

  it("cleans up window mousemove/mouseup drag listeners when DesignTree unmounts mid-drag", () => {
    const ws = createMockWorkspace("x-origin");
    const addedMove = new Set<EventListenerOrEventListenerObject>();
    const addedUp = new Set<EventListenerOrEventListenerObject>();
    const origAdd = window.addEventListener.bind(window);
    const origRemove = window.removeEventListener.bind(window);

    vi.spyOn(window, "addEventListener").mockImplementation((type, listener, options) => {
      if (type === "mousemove") addedMove.add(listener);
      if (type === "mouseup") addedUp.add(listener);
      return origAdd(type, listener, options);
    });
    vi.spyOn(window, "removeEventListener").mockImplementation((type, listener, options) => {
      if (type === "mousemove") addedMove.delete(listener);
      if (type === "mouseup") addedUp.delete(listener);
      return origRemove(type, listener, options);
    });

    const { container, unmount } = render(
      <DesignTree
        scopes={ws.scopes}
        selectedSignal={null}
        c1={35}
        onSelectSignal={() => {}}
        onToggleWatch={() => {}}
        onRunCone={() => {}}
        onRunXOrigin={() => {}}
      />,
    );

    const root = screen.getByTestId("design-tree");
    vi.spyOn(root, "getBoundingClientRect").mockReturnValue({
      x: 0,
      y: 0,
      top: 0,
      left: 0,
      right: 260,
      bottom: 400,
      width: 260,
      height: 400,
      toJSON: () => ({}),
    });

    const splitter = container.querySelector(".explorer-splitter") as HTMLElement;
    expect(splitter).toBeTruthy();

    fireEvent.mouseDown(splitter, { clientY: 160 });
    expect(addedMove.size).toBe(1);
    expect(addedUp.size).toBe(1);

    // Unmount mid-drag without firing mouseup — listeners must be detached.
    unmount();
    expect(addedMove.size).toBe(0);
    expect(addedUp.size).toBe(0);
  });

  it("cleans up window mousemove/mouseup scrollbar drag listeners when TraceView unmounts mid-drag", () => {
    const ws = createMockWorkspace("x-origin");
    ws.ui_state.viewport = { t_start: 10, t_end: 40, cursor_primary: 20, cursor_secondary: null };
    const wave = createMockWaveformWindow(ws);
    wave.t_start = 10;
    wave.t_end = 40;
    wave.end_time = 100;

    const addedMove = new Set<EventListenerOrEventListenerObject>();
    const addedUp = new Set<EventListenerOrEventListenerObject>();
    const origAdd = window.addEventListener.bind(window);
    const origRemove = window.removeEventListener.bind(window);

    vi.spyOn(window, "addEventListener").mockImplementation((type, listener, options) => {
      if (type === "mousemove") addedMove.add(listener);
      if (type === "mouseup") addedUp.add(listener);
      return origAdd(type, listener, options);
    });
    vi.spyOn(window, "removeEventListener").mockImplementation((type, listener, options) => {
      if (type === "mousemove") addedMove.delete(listener);
      if (type === "mouseup") addedUp.delete(listener);
      return origRemove(type, listener, options);
    });

    const { unmount } = render(
      <TraceView
        waveform={wave}
        annotations={[]}
        radix="hex"
        theme="archival-lab-light"
        selectedSignal={null}
        onSelectSignal={() => {}}
        onFocusTime={() => {}}
        onZoomBy={() => {}}
        onRemoveSignal={() => {}}
        onRunCone={() => {}}
        onRunXOrigin={() => {}}
      />,
    );

    const hThumb = screen.getByTestId("wave-hscroll-thumb");
    fireEvent.mouseDown(hThumb, { button: 0, clientX: 50 });
    expect(addedMove.size).toBe(1);
    expect(addedUp.size).toBe(1);

    // Unmount mid-drag without mouseup — window listeners must be removed.
    unmount();
    expect(addedMove.size).toBe(0);
    expect(addedUp.size).toBe(0);
  });

  it("invokes unlisten immediately when App unmounts before subscribeStudioEvents resolves (StrictMode race)", async () => {
    let resolveSub!: (fn: UnlistenFn) => void;
    const deferred = new Promise<UnlistenFn>((res) => {
      resolveSub = res;
    });
    const unlistenSpy = vi.fn();
    vi.spyOn(backend, "subscribeStudioEvents").mockReturnValue(deferred);

    const { unmount } = render(<App />);
    // Simulate StrictMode rapid unmount before the async subscription resolves.
    unmount();
    expect(unlistenSpy).not.toHaveBeenCalled();

    await act(async () => {
      resolveSub(unlistenSpy);
      await deferred;
    });

    expect(unlistenSpy).toHaveBeenCalledTimes(1);
  });

  it("prevents overlapping in-flight getOllamaJob polls and tears down cleanly", async () => {
    vi.useFakeTimers();

    let resolvePoll!: (job: OllamaJobStatus) => void;
    const getJobSpy = vi.spyOn(backend, "getOllamaJob").mockImplementation(
      () =>
        new Promise<OllamaJobStatus>((res) => {
          resolvePoll = res;
        }),
    );

    const handleJobSpy = vi.fn().mockResolvedValue(undefined);
    useStudioStore.setState({
      activeAiJobId: "job-42",
      aiLoading: true,
    });

    const getState = () => ({
      ...useStudioStore.getState(),
      handleOllamaJob: handleJobSpy,
    });

    // Calling startAiFallbackPoller twice must deduplicate to a single active timer.
    startAiFallbackPoller(getState, 600);
    startAiFallbackPoller(getState, 600);

    // First interval tick fires one poll request.
    await vi.advanceTimersByTimeAsync(600);
    expect(getJobSpy).toHaveBeenCalledTimes(1);
    expect(getJobSpy).toHaveBeenCalledWith("job-42");

    // Subsequent interval ticks while first request is still pending must NOT overlap.
    await vi.advanceTimersByTimeAsync(1800);
    expect(getJobSpy).toHaveBeenCalledTimes(1);

    // Resolve the in-flight request with a completed status.
    resolvePoll({
      job_id: "job-42",
      status: "completed",
      mode: "ask",
      intent: "x_origin_debug",
      used_evidence: true,
      model: "qwen2.5-coder:7b",
      headline: "Done",
      detail: "Root cause found",
      partial_text: "Root cause found",
      citations: [],
      error: null,
      cancelled: false,
      updated_at_ms: Date.now(),
    });
    await Promise.resolve();
    await Promise.resolve();

    expect(handleJobSpy).toHaveBeenCalledTimes(1);

    // Teardown stops any further polling.
    stopAiFallbackPoller();
    await vi.advanceTimersByTimeAsync(1800);
    expect(getJobSpy).toHaveBeenCalledTimes(1);
  });

  it("updates SourceView focusLine on the same open file without a stale contextmenu closure", () => {
    const sampleRtl = [
      "module pipe(",
      "  input logic clk,",
      "  input logic rst_n,",
      "  output logic [7:0] data_out",
      ");",
      "  always_ff @(posedge clk) data_out <= 8'h00;",
      "endmodule",
    ].join("\n");

    const toggleBp = vi.fn();
    const { container, rerender } = render(
      <SourceView
        file="demo/pipe.sv"
        text={sampleRtl}
        focusLine={2}
        sourceFiles={["demo/pipe.sv"]}
        causalSignals={[]}
        liveSignals={[]}
        c1={20}
        onSelectFile={() => {}}
        onToggleLineBreakpoint={toggleBp}
      />,
    );

    expect(screen.getByTestId("source-live-badge")).toHaveTextContent("line 2");
    const editorDomBefore = container.querySelector(".cm-editor");
    expect(editorDomBefore).toBeTruthy();

    // Update focusLine on the SAME file and text — editor should not be recreated.
    rerender(
      <SourceView
        file="demo/pipe.sv"
        text={sampleRtl}
        focusLine={6}
        sourceFiles={["demo/pipe.sv"]}
        causalSignals={[]}
        liveSignals={[]}
        c1={20}
        onSelectFile={() => {}}
        onToggleLineBreakpoint={toggleBp}
      />,
    );

    expect(screen.getByTestId("source-live-badge")).toHaveTextContent("line 6");
    expect(container.querySelector(".cm-editor")).toBe(editorDomBefore);

    // Right-click inside CodeMirror when posAtCoords returns null; the fallback
    // line must read the updated focusLine (6), not the initial mount closure (2).
    vi.spyOn(EditorView.prototype, "posAtCoords").mockReturnValue(null);
    const cmContent = container.querySelector(".cm-content") as HTMLElement;
    expect(cmContent).toBeTruthy();
    fireEvent.contextMenu(cmContent, { clientX: 40, clientY: 40 });

    const bpMenuItem = screen.getByTestId("source-ctx-toggle-bp");
    expect(bpMenuItem).toHaveTextContent("(:6)");
    fireEvent.click(bpMenuItem);
    expect(toggleBp).toHaveBeenCalledWith("demo/pipe.sv", 6);
  });
});
