import { beforeEach, describe, expect, it } from "vitest";
import { fireEvent, render, screen, waitFor } from "@testing-library/react";
import { App } from "../App";
import { resetMockBackend } from "../backend";
import {
  echoStudioTcl,
  resetStudioCrossProbe,
  studioCrossProbe,
} from "../store/crossProbeBridge";
import { useStudioStore } from "../store/studioStore";

describe("Silicon Slate Phase 2 — Shared CrossProbeStore, BottomStrip & SILICON_VERDICTS", () => {
  beforeEach(() => {
    window.localStorage.clear();
    resetMockBackend("x-origin");
    resetStudioCrossProbe();
    useStudioStore.setState({
      workspace: null,
      waveform: null,
      sourcePath: null,
      sourceText: "",
      sourceLine: 1,
      selectedSignal: null,
      radix: "hex",
      layoutPreset: "debug",
      focusMode: "debug",
      theme: "daylight-hybrid",
      showWelcome: false,
      paletteOpen: false,
      shortcutsOpen: false,
      diffModalOpen: false,
      whatIfOpen: false,
      whatIfTargetSignal: null,
      whatIfLoading: false,
      whatIfResult: null,
      simBusy: false,
      aiLoading: false,
      copilotMessages: [],
      statusMessage: null,
      errorMessage: null,
      activeDockPanel: null,
    });
  });

  it("mounts the collapsed Silicon Slate BottomStrip with Tcl echo and expands via Ctrl+`", async () => {
    render(<App />);
    await waitFor(() => expect(screen.getByTestId("swk-bottom-strip")).toBeInTheDocument());

    const strip = screen.getByTestId("swk-bottom-strip");
    expect(strip).toHaveAttribute("data-expanded", "false");

    echoStudioTcl("run 25ns");
    await waitFor(() => expect(screen.getByText("> run 25ns")).toBeInTheDocument());

    fireEvent.keyDown(window, { key: "`", ctrlKey: true });
    await waitFor(() => expect(strip).toHaveAttribute("data-expanded", "true"));

    const tclInput = screen.getByLabelText("Tcl command input");
    fireEvent.change(tclInput, { target: { value: "step" } });
    fireEvent.keyDown(tclInput, { key: "Enter" });

    await waitFor(() => {
      expect(studioCrossProbe.getState().tclHistory).toContain("step");
    });
  });

  it("synchronizes Studio cursor, source focus, and driver trace hops into studioCrossProbe", async () => {
    render(<App />);
    await waitFor(() => expect(screen.getByTestId("design-tree")).toBeInTheDocument());

    await useStudioStore.getState().runCone("x_origin_pipe.data_out", 25);

    const state = studioCrossProbe.getState();
    expect(state.selectedSignal).toBe("x_origin_pipe.data_out");
    expect(state.lastTclEcho).toBe("drivers x_origin_pipe.data_out -time 25");
    expect(state.traceHops.length).toBeGreaterThanOrEqual(1);
    expect(state.traceHops[state.traceHops.length - 1]?.direction).toBe("driver");
  });
});
