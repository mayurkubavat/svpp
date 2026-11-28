import { beforeEach, describe, expect, it } from "vitest";
import { fireEvent, render, screen, waitFor } from "@testing-library/react";
import { App } from "./App";
import { resetMockBackend } from "./backend";
import { useStudioStore } from "./store/studioStore";

describe("SVRun Studio workbench", () => {
  beforeEach(() => {
    resetMockBackend("x-origin");
    useStudioStore.setState({
      workspace: null,
      waveform: null,
      sourcePath: null,
      sourceText: "",
      sourceLine: 1,
      selectedSignal: null,
      radix: "hex",
      layoutPreset: "debug",
      theme: "dark",
      showWelcome: false,
      paletteOpen: false,
      shortcutsOpen: false,
      diffModalOpen: false,
      aiLoading: false,
      copilotMessages: [],
      statusMessage: null,
      errorMessage: null,
      activeDockPanel: null,
    });
  });

  it("boots into Dockview workspace with DesignTree, TraceView, SourceView, Schematic, and HITL cards", async () => {
    render(<App />);

    await waitFor(() => {
      expect(screen.getByTestId("design-tree")).toBeInTheDocument();
      expect(screen.getByTestId("trace-view")).toBeInTheDocument();
      expect(screen.getByTestId("source-view")).toBeInTheDocument();
      expect(screen.getByTestId("cone-schematic")).toBeInTheDocument();
      expect(screen.getByTestId("proposals-copilot")).toBeInTheDocument();
    });

    expect(screen.getByText(/127\.0\.0\.1:7474/)).toBeInTheDocument();
    expect(screen.getByText(/X-propagation detected on x_origin_pipe\.data_out/)).toBeInTheDocument();
  });

  it("opens Command Palette (Cmd+K), Shortcut Sheet (?), and toggles Dark/Light theme", async () => {
    render(<App />);
    await waitFor(() => expect(screen.getByTestId("design-tree")).toBeInTheDocument());

    fireEvent.keyDown(window, { key: "k", metaKey: true });
    expect(screen.getByRole("dialog", { name: "Command palette" })).toBeInTheDocument();
    fireEvent.keyDown(window, { key: "Escape" });
    expect(screen.queryByRole("dialog", { name: "Command palette" })).not.toBeInTheDocument();

    fireEvent.click(screen.getByRole("button", { name: "Keyboard shortcuts" }));
    expect(screen.getByRole("dialog")).toBeInTheDocument();
    fireEvent.keyDown(window, { key: "Escape" });

    const themeBtn = screen.getByRole("button", { name: "Toggle theme" });
    expect(document.documentElement.dataset.theme).toBe("dark");
    fireEvent.click(themeBtn);
    expect(document.documentElement.dataset.theme).toBe("light");
  });

  it("resolves a HITL decision card and asks local Ollama with clickable citations", async () => {
    render(<App />);
    await waitFor(() =>
      expect(screen.getByText("Zoom to X Origin")).toBeInTheDocument(),
    );

    fireEvent.click(screen.getByText("Zoom to X Origin"));
    await waitFor(() => {
      expect(screen.getByText(/Chosen:/)).toBeInTheDocument();
    });

    const askInput = screen.getByLabelText("Ask Ollama");
    fireEvent.change(askInput, { target: { value: "Why is stage1_q X?" } });
    fireEvent.submit(askInput.closest("form")!);

    await waitFor(() => {
      expect(screen.getByRole("button", { name: "demo/x_origin_pipe.sv:6" })).toBeInTheDocument();
    });
  });

  it("switches demos and renders WelcomePane launchpad", async () => {
    render(<App />);
    await waitFor(() => expect(screen.getByTestId("design-tree")).toBeInTheDocument());

    const demoSelect = screen.getByLabelText("Select built-in demo");
    fireEvent.change(demoSelect, { target: { value: "tristate" } });

    await waitFor(() => {
      expect(screen.getAllByText(/Demo: Tri-State Bus/).length).toBeGreaterThanOrEqual(1);
    });

    useStudioStore.getState().setShowWelcome(true);
    await waitFor(() => {
      expect(screen.getByTestId("welcome-pane")).toBeInTheDocument();
    });
  });
});
