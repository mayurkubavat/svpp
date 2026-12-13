import { beforeEach, describe, expect, it } from "vitest";
import { fireEvent, render, screen, waitFor } from "@testing-library/react";
import { App } from "./App";
import { resetMockBackend } from "./backend";
import { useStudioStore } from "./store/studioStore";

describe("SV++ Studio workbench", () => {
  beforeEach(() => {
    window.localStorage.clear();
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
      theme: "graphite-mono-light",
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

  it("boots into Dockview workspace with svTree, svWave, svSource, svCone, and svAgent hidden by default", async () => {
    render(<App />);

    await waitFor(() => {
      expect(screen.getByTestId("design-tree")).toBeInTheDocument();
      expect(screen.getByTestId("trace-view")).toBeInTheDocument();
      expect(screen.getByTestId("source-view")).toBeInTheDocument();
      expect(screen.getByTestId("cone-schematic")).toBeInTheDocument();
    });

    // svAgent right pane stays OFF by default until user explicitly toggles it on
    expect(screen.queryByTestId("proposals-copilot")).not.toBeInTheDocument();
    expect(screen.getByTestId("tb-toggle-right")).toHaveAttribute("aria-pressed", "false");

    expect(screen.getByText(/127\.0\.0\.1:7474/)).toBeInTheDocument();
    expect(screen.getByTestId("ollama-status-pill")).toHaveTextContent(/Ollama:/);
    expect(screen.getByTestId("mcp-bridge-pill")).toHaveTextContent(/MCP: live/);
    expect(screen.getByTestId("sim-transport")).toBeInTheDocument();

    // Toggling svAgent ON reveals HITL cards and local Ollama pane
    fireEvent.click(screen.getByTestId("tb-toggle-right"));
    await waitFor(() => {
      expect(screen.getByTestId("proposals-copilot")).toBeInTheDocument();
      expect(screen.getByText(/X-propagation detected on x_origin_pipe\.data_out/)).toBeInTheDocument();
    });
  });

  it("opens Command Palette (Cmd+K), Shortcut Sheet (?), and switches swappable Studio themes", async () => {
    render(<App />);
    await waitFor(() => expect(screen.getByTestId("design-tree")).toBeInTheDocument());

    fireEvent.keyDown(window, { key: "k", metaKey: true });
    expect(screen.getByRole("dialog", { name: "Command palette" })).toBeInTheDocument();
    fireEvent.keyDown(window, { key: "Escape" });
    expect(screen.queryByRole("dialog", { name: "Command palette" })).not.toBeInTheDocument();

    fireEvent.click(screen.getByRole("button", { name: "Keyboard shortcuts" }));
    expect(screen.getByRole("dialog")).toBeInTheDocument();
    fireEvent.keyDown(window, { key: "Escape" });

    const switcher = screen.getByTestId("theme-switcher") as HTMLSelectElement;
    expect(switcher.value).toBe("graphite-mono-light");
    expect(document.documentElement.dataset.theme).toBe("graphite-mono-light");

    fireEvent.change(switcher, { target: { value: "graphite-mono-dark" } });
    expect(document.documentElement.dataset.theme).toBe("graphite-mono-dark");
    expect(window.localStorage.getItem("svpp.theme")).toBe("graphite-mono-dark");

    fireEvent.change(switcher, { target: { value: "apple-calendar-dark" } });
    expect(document.documentElement.dataset.theme).toBe("apple-calendar-dark");
    expect(window.localStorage.getItem("svpp.theme")).toBe("apple-calendar-dark");

    fireEvent.change(switcher, { target: { value: "silicon-dark" } });
    expect(document.documentElement.dataset.theme).toBe("silicon-dark");
    expect(window.localStorage.getItem("svpp.theme")).toBe("silicon-dark");

    fireEvent.change(switcher, { target: { value: "high-contrast" } });
    expect(document.documentElement.dataset.theme).toBe("high-contrast");
    expect(window.localStorage.getItem("svpp.theme")).toBe("high-contrast");

    fireEvent.change(switcher, { target: { value: "obsidian-eda-dark" } });
    expect(document.documentElement.dataset.theme).toBe("obsidian-eda-dark");
    expect(window.localStorage.getItem("svpp.theme")).toBe("obsidian-eda-dark");

    fireEvent.change(switcher, { target: { value: "slate-eda-hybrid" } });
    expect(document.documentElement.dataset.theme).toBe("slate-eda-hybrid");
    expect(window.localStorage.getItem("svpp.theme")).toBe("slate-eda-hybrid");

    // Activity rail renders workbench controls and toggles wide-wave layout cleanly
    expect(screen.getByTestId("activity-rail")).toBeInTheDocument();
    fireEvent.click(screen.getByTestId("rail-wide-wave"));
    expect(screen.getByTestId("dockview-workspace")).toHaveAttribute("data-preset", "wide-wave");
  });

  it("resolves a HITL decision card and asks local Ollama with clickable citations", async () => {
    render(<App />);
    await waitFor(() => expect(screen.getByTestId("tb-toggle-right")).toBeInTheDocument());
    fireEvent.click(screen.getByTestId("tb-toggle-right"));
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

  it("drives Sim Transport Bar (Reset, Step Δ, Step Time, Run +50t, Run to End)", async () => {
    render(<App />);
    await waitFor(() => expect(screen.getByTestId("sim-transport")).toBeInTheDocument());

    fireEvent.click(screen.getByRole("button", { name: "Reset" }));
    await waitFor(() => {
      expect(screen.getByTestId("sim-clock-pill")).toHaveTextContent("t=0 · Δ0");
    });

    fireEvent.click(screen.getByRole("button", { name: "Step Δ" }));
    await waitFor(() => {
      expect(screen.getByTestId("sim-clock-pill")).toHaveTextContent("t=0 · Δ1");
    });

    fireEvent.click(screen.getByRole("button", { name: "Step Time" }));
    await waitFor(() => {
      expect(screen.getByTestId("sim-clock-pill")).toHaveTextContent("t=5 · Δ3");
    });

    fireEvent.click(screen.getByRole("button", { name: "Run +50t" }));
    await waitFor(() => {
      expect(screen.getByTestId("sim-clock-pill")).toHaveTextContent("t=55");
    });

    fireEvent.click(screen.getByRole("button", { name: "Run to End" }));
    await waitFor(() => {
      expect(screen.getByTestId("sim-clock-pill")).toHaveTextContent("t=140");
    });
  });

  it("opens What-If Force Drawer, runs counterfactual probe, displays diff table and jumps", async () => {
    render(<App />);
    await waitFor(() => expect(screen.getByTestId("design-tree")).toBeInTheDocument());

    // Select stage1_q in the clean Signals table and open What-If drawer from toolbar.
    fireEvent.click(screen.getByTestId("tree-sig-x_origin_pipe.stage1_q"));
    fireEvent.click(screen.getByTestId("tb-whatif"));
    await waitFor(() => {
      expect(screen.getByTestId("whatif-drawer")).toBeInTheDocument();
    });

    fireEvent.change(screen.getByLabelText("Force literal 1"), { target: { value: "8'h00" } });
    fireEvent.change(screen.getByLabelText("What-if tick window"), { target: { value: "20" } });
    fireEvent.click(screen.getByRole("button", { name: "Run What-If Probe" }));

    await waitFor(() => {
      expect(screen.getByText("rolled_back")).toBeInTheDocument();
      expect(screen.getByRole("table", { name: "What-if signal differences" })).toBeInTheDocument();
      expect(screen.getByText(/what_if probe @ t=/)).toBeInTheDocument();
    });

    const jumpBtns = screen.getAllByRole("button", { name: "Jump" });
    fireEvent.click(jumpBtns[0]);
    await waitFor(() => {
      expect(screen.queryByTestId("whatif-drawer")).not.toBeInTheDocument();
    });
  });

  it("renders native C++23 flat svpp.evidence/1 packets (without .payload) without crashing", async () => {
    render(<App />);
    await waitFor(() => expect(screen.getByTestId("design-tree")).toBeInTheDocument());

    const ws = useStudioStore.getState().workspace!;
    const flatCppEvidence = {
      schema: "svpp.evidence/1",
      kind: "find_x_origin",
      summary: "X origin at x_origin_pipe.stage1_q",
      x_origin_signal: "x_origin_pipe.stage1_q",
      x_origin_time: 15,
      x_origin_loc: "demo/x_origin_pipe.sv:23",
      cone: [
        {
          signal: "x_origin_pipe.data_out",
          depth: 0,
          value: "8'hxx",
          last_change_time: 25,
          source_loc: "demo/x_origin_pipe.sv:43",
          inputs: ["x_origin_pipe.stage2_q"],
        },
        {
          signal: "x_origin_pipe.stage1_q",
          depth: 1,
          value: "8'hxx",
          last_change_time: 15,
          source_loc: "demo/x_origin_pipe.sv:41",
          inputs: [],
        },
      ],
    };

    useStudioStore.setState({
      workspace: {
        ...ws,
        last_evidence: flatCppEvidence as unknown as typeof ws.last_evidence,
      },
    });

    await waitFor(() => {
      expect(screen.getByTestId("cone-schematic")).toHaveTextContent(
        "X-Origin: x_origin_pipe.data_out ← x_origin_pipe.stage1_q",
      );
    });
  });
});
