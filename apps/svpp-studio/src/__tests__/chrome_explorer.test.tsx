// Track 4 Studio UI Chrome & VCS/Xcelium Explorer Verification Suite:
// - PortalMenu rendering in document.body @ z-index: 10000, viewport clamping, Escape/outside/resize dismiss
// - MenuBar Portal dropdowns across File/Demos/View/Evidence/Help
// - Dockview dropzone cleanup on Escape / dragend / drop
// - VCS/Xcelium collapsible nested Design Hierarchy tree + clean Signals table
//   with ZERO inline row buttons (`+`, `Cone`, `X?`, `W?`), multi-select, DnD MIME dual-write,
//   keyboard shortcuts (`Enter`, `Ctrl+D`, tree arrow nav), and Portal right-click context menu actions
// - Narrow-pane Copilot & SourceView responsive structure

import { beforeEach, describe, expect, it, vi } from "vitest";
import { fireEvent, render, screen, waitFor, within } from "@testing-library/react";
import { App } from "../App";
import { resetMockBackend } from "../backend";
import {
  buildHierarchyTree,
  DesignTree,
  DND_SIGNAL_MIME,
  DND_SIGNALS_MIME,
} from "../components/DesignTree";
import { MenuBar, type MenuDef } from "../components/MenuBar";
import { computeClampedMenuPosition, PortalMenu } from "../components/PortalMenu";
import { SourceView } from "../components/SourceView";
import { clearOrphanedDockviewDropzones } from "../components/WorkbenchDock";
import { useStudioStore } from "../store/studioStore";
import type { ScopeNode } from "../types";

function createDataTransfer(): DataTransfer {
  const store = new Map<string, string>();
  return {
    dropEffect: "copy",
    effectAllowed: "all",
    files: [] as unknown as FileList,
    items: [] as unknown as DataTransferItemList,
    get types() {
      return Array.from(store.keys());
    },
    clearData: (fmt?: string) => {
      if (fmt) store.delete(fmt);
      else store.clear();
    },
    getData: (fmt: string) => store.get(fmt) ?? "",
    setData: (fmt: string, val: string) => {
      store.set(fmt, val);
    },
    setDragImage: vi.fn(),
  } as unknown as DataTransfer;
}

const MULTI_SCOPE_FIXTURE: ScopeNode[] = [
  {
    scope: "tb_top",
    signals: [
      {
        path: "tb_top.clk",
        name: "clk",
        scope: "tb_top",
        width: 1,
        signed: false,
        value_at_c1: "1'b1",
        has_x: false,
        has_z: false,
        watched: true,
        in_cone: false,
      },
      {
        path: "tb_top.rst_n",
        name: "rst_n",
        scope: "tb_top",
        width: 1,
        signed: false,
        value_at_c1: "1'b0",
        has_x: false,
        has_z: false,
        watched: false,
        in_cone: false,
      },
    ],
  },
  {
    scope: "tb_top.u_dut.u_alu",
    signals: [
      {
        path: "tb_top.u_dut.u_alu.op_a",
        name: "op_a",
        scope: "tb_top.u_dut.u_alu",
        width: 32,
        signed: true,
        value_at_c1: "32'h0000_0005",
        has_x: false,
        has_z: false,
        watched: false,
        in_cone: false,
      },
      {
        path: "tb_top.u_dut.u_alu.result",
        name: "result",
        scope: "tb_top.u_dut.u_alu",
        width: 32,
        signed: false,
        value_at_c1: "32'bxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxx",
        has_x: true,
        has_z: false,
        watched: true,
        in_cone: true,
      },
      {
        path: "tb_top.u_dut.u_alu.valid",
        name: "valid",
        scope: "tb_top.u_dut.u_alu",
        width: 1,
        signed: false,
        value_at_c1: "1'b1",
        has_x: false,
        has_z: false,
        watched: false,
        in_cone: false,
      },
    ],
  },
  {
    scope: "tb_top.u_dut.gen_lane[0]",
    signals: [
      {
        path: "tb_top.u_dut.gen_lane[0].lane_en",
        name: "lane_en",
        scope: "tb_top.u_dut.gen_lane[0]",
        width: 1,
        signed: false,
        value_at_c1: "1'b1",
        has_x: false,
        has_z: false,
        watched: false,
        in_cone: false,
      },
    ],
  },
  {
    scope: "tb_top.u_axi_if",
    signals: [
      {
        path: "tb_top.u_axi_if.awvalid",
        name: "awvalid",
        scope: "tb_top.u_axi_if",
        width: 1,
        signed: false,
        value_at_c1: "1'bz",
        has_x: false,
        has_z: true,
        watched: false,
        in_cone: false,
      },
    ],
  },
  {
    scope: "axi_pkg",
    signals: [
      {
        path: "axi_pkg.burst_len",
        name: "burst_len",
        scope: "axi_pkg",
        width: 8,
        signed: false,
        value_at_c1: "8'h0f",
        has_x: false,
        has_z: false,
        watched: false,
        in_cone: false,
      },
    ],
  },
];

describe("Track 4: PortalMenu, MenuBar, Dockview Cleanup & VCS/Xcelium Explorer", () => {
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
      theme: "apple-calendar-light",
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

  // ---------------------------------------------------------------------------
  // 1. PortalMenu viewport clamping, body mount, z-index, and dismiss triggers
  // ---------------------------------------------------------------------------
  it("renders PortalMenu in document.body at z-index 10000 and dismisses on Escape, outside click, and resize", () => {
    const onClose = vi.fn();
    const { container } = render(
      <div style={{ overflow: "hidden", position: "relative", zIndex: 1 }}>
        <PortalMenu
          open={true}
          onClose={onClose}
          position={{ x: 120, y: 80 }}
          testId="custom-portal-menu"
          ariaLabel="Test Portal Menu"
        >
          <button type="button" role="menuitem" className="menu-item">
            Item A
          </button>
        </PortalMenu>
      </div>,
    );

    const menu = screen.getByTestId("custom-portal-menu");
    // Escaped overflow:hidden parent and mounted directly on document.body
    expect(container.contains(menu)).toBe(false);
    expect(menu.parentElement).toBe(document.body);
    expect(menu).toHaveAttribute("data-portal-menu", "true");
    expect(menu.style.position).toBe("fixed");
    expect(menu.style.zIndex).toBe("10000");

    // Escape dismisses
    fireEvent.keyDown(document, { key: "Escape" });
    expect(onClose).toHaveBeenCalledTimes(1);

    // Outside pointerdown dismisses
    fireEvent.pointerDown(document.body);
    expect(onClose).toHaveBeenCalledTimes(2);

    // Window resize dismisses
    fireEvent(window, new Event("resize"));
    expect(onClose).toHaveBeenCalledTimes(3);
  });

  it("clamps PortalMenu coordinates inside viewport edges and flips vertically when near bottom", () => {
    const rightBottom = computeClampedMenuPosition({
      position: { x: 1000, y: 650 },
      placement: "pointer",
      menuWidth: 240,
      menuHeight: 200,
      viewportWidth: 1024,
      viewportHeight: 680,
    });
    expect(rightBottom.left).toBe(1024 - 240 - 6);
    expect(rightBottom.top).toBe(680 - 200 - 6);

    const flippedAbove = computeClampedMenuPosition({
      anchorRect: { left: 20, top: 600, right: 80, bottom: 624, width: 60, height: 24 },
      placement: "bottom-start",
      menuWidth: 220,
      menuHeight: 180,
      viewportWidth: 1024,
      viewportHeight: 680,
    });
    expect(flippedAbove.left).toBe(20);
    expect(flippedAbove.top).toBe(600 - 180 - 3);
  });

  // ---------------------------------------------------------------------------
  // 2. MenuBar renders every dropdown in a Portal (never trapped in header)
  // ---------------------------------------------------------------------------
  it("renders MenuBar dropdowns inside document.body via PortalMenu and supports hover switching & actions", () => {
    const onSave = vi.fn();
    const onTheme = vi.fn();
    const menus: MenuDef[] = [
      { label: "File", items: [{ label: "Save Layout", keys: "⌘S", onClick: onSave }] },
      { label: "View", items: [{ label: "Theme: Hi-Con", onClick: onTheme }] },
    ];

    render(<MenuBar menus={menus} />);
    const header = screen.getByTestId("unified-top-toolbar");

    fireEvent.click(screen.getByTestId("menu-trigger-File"));
    const fileDrop = screen.getByTestId("menu-dropdown-File");
    expect(fileDrop.parentElement).toBe(document.body);
    expect(header.contains(fileDrop)).toBe(false);
    expect(fileDrop.style.zIndex).toBe("10000");

    // Hover switches cleanly to View dropdown
    fireEvent.mouseEnter(screen.getByTestId("menu-trigger-View"));
    expect(screen.queryByTestId("menu-dropdown-File")).not.toBeInTheDocument();
    const viewDrop = screen.getByTestId("menu-dropdown-View");
    expect(viewDrop.parentElement).toBe(document.body);

    fireEvent.click(within(viewDrop).getByRole("menuitem", { name: "Theme: Hi-Con" }));
    expect(onTheme).toHaveBeenCalledTimes(1);
    expect(screen.queryByTestId("menu-dropdown-View")).not.toBeInTheDocument();
  });

  // ---------------------------------------------------------------------------
  // 3. Dockview dropzone cleanup safety net
  // ---------------------------------------------------------------------------
  it("purges orphaned Dockview dropzone overlays on Escape and explicit cleanup", async () => {
    render(<App />);
    await waitFor(() => expect(screen.getByTestId("dockview-workspace")).toBeInTheDocument());

    const dockRoot = screen.getByTestId("dockview-workspace");
    const dropzone = document.createElement("div");
    dropzone.className = "dv-drop-target-dropzone";
    const sel = document.createElement("div");
    sel.className = "dv-drop-target-selection";
    dropzone.appendChild(sel);
    dockRoot.classList.add("dv-drop-target");
    dockRoot.appendChild(dropzone);

    expect(dockRoot.querySelectorAll(".dv-drop-target-dropzone").length).toBe(1);

    fireEvent.keyDown(window, { key: "Escape" });
    expect(dockRoot.querySelectorAll(".dv-drop-target-dropzone").length).toBe(0);
    expect(dockRoot.querySelectorAll(".dv-drop-target-selection").length).toBe(0);
    expect(dockRoot.classList.contains("dv-drop-target")).toBe(false);

    // Direct helper test with anchor + container overlay
    const container = document.createElement("div");
    container.className = "dv-drop-target-container";
    const anchor = document.createElement("div");
    anchor.className = "dv-drop-target-anchor";
    container.appendChild(anchor);
    dockRoot.appendChild(container);
    expect(clearOrphanedDockviewDropzones(dockRoot)).toBeGreaterThanOrEqual(1);
    expect(dockRoot.querySelectorAll(".dv-drop-target-container").length).toBe(0);
    expect(dockRoot.querySelectorAll(".dv-drop-target-anchor").length).toBe(0);
  });

  it("resets Dockview DragAndDropObserver via synthetic dragleave on cancelled drag so subsequent drags still work", async () => {
    if (typeof globalThis.PointerEvent === "undefined") {
      (globalThis as unknown as { PointerEvent: typeof MouseEvent }).PointerEvent = MouseEvent;
    }
    render(<App />);
    await waitFor(() => expect(screen.getByTestId("dockview-workspace")).toBeInTheDocument());

    const dockRoot = screen.getByTestId("dockview-workspace");
    const tabs = Array.from(dockRoot.querySelectorAll<HTMLElement>(".dv-tab"));
    const contents = Array.from(dockRoot.querySelectorAll<HTMLElement>(".dv-content-container"));
    expect(tabs.length).toBeGreaterThanOrEqual(2);
    expect(contents.length).toBeGreaterThanOrEqual(2);

    const dragTab = tabs[0];
    const targetContent = contents[1];
    Object.defineProperty(targetContent, "offsetWidth", { configurable: true, value: 400 });
    Object.defineProperty(targetContent, "offsetHeight", { configurable: true, value: 300 });
    vi.spyOn(targetContent, "getBoundingClientRect").mockReturnValue({
      left: 100,
      top: 100,
      right: 500,
      bottom: 400,
      width: 400,
      height: 300,
      x: 100,
      y: 100,
      toJSON: () => ({}),
    });

    const dragLeaveSpy = vi.fn();
    targetContent.addEventListener("dragleave", dragLeaveSpy);

    const hasDropOverlay = () =>
      dockRoot.querySelector(".dv-drop-target-dropzone, .dv-drop-target-anchor") !== null;

    const initialGroupTabCounts = Array.from(dockRoot.querySelectorAll(".dv-groupview")).map(
      (g) => g.querySelectorAll(".dv-tab").length,
    );

    const dt = createDataTransfer();
    // 1st drag: real Dockview tab dragstart -> dragenter -> dragover -> mount real dropzone
    fireEvent.dragStart(dragTab, { dataTransfer: dt });
    fireEvent.dragEnter(targetContent, { dataTransfer: dt });
    fireEvent.dragOver(targetContent, { dataTransfer: dt, clientX: 300, clientY: 250 });

    expect(hasDropOverlay()).toBe(true);

    // Cancel drag via Escape (no drop / no native dragleave): must notify dragleave & purge dropzone WITHOUT moving panels
    fireEvent.keyDown(window, { key: "Escape" });
    expect(dragLeaveSpy).toHaveBeenCalledTimes(1);
    expect(hasDropOverlay()).toBe(false);
    expect(dockRoot.querySelectorAll(".dv-drop-target-container").length).toBe(0);
    const afterCancelGroupTabCounts = Array.from(dockRoot.querySelectorAll(".dv-groupview")).map(
      (g) => g.querySelectorAll(".dv-tab").length,
    );
    expect(afterCancelGroupTabCounts).toEqual(initialGroupTabCounts);

    // Let Dockview Html5DragSource's 0ms dragend transfer disposer flush before starting a new drag
    await new Promise((r) => setTimeout(r, 15));

    // 2nd drag on the exact same pane: Dockview Droptarget must NOT be desynced and must mount a fresh dropzone!
    const dt2 = createDataTransfer();
    fireEvent.dragStart(dragTab, { dataTransfer: dt2 });
    fireEvent.dragEnter(targetContent, { dataTransfer: dt2 });
    fireEvent.dragOver(targetContent, { dataTransfer: dt2, clientX: 300, clientY: 250 });
    expect(hasDropOverlay()).toBe(true);

    // End 2nd drag cleanly via dragend
    fireEvent.dragEnd(dragTab, { dataTransfer: dt2 });
    await waitFor(() => {
      expect(hasDropOverlay()).toBe(false);
    });
  });

  // ---------------------------------------------------------------------------
  // 4. VCS / Xcelium (SimVision)-Style Hierarchy Tree & Clean Signals Table
  // ---------------------------------------------------------------------------
  it("builds nested VCS/Xcelium hierarchy tree with scope kinds and recursive signal counts", () => {
    const roots = buildHierarchyTree(MULTI_SCOPE_FIXTURE);
    expect(roots.map((r) => r.fullPath)).toEqual(["tb_top", "axi_pkg"]);
    expect(roots[0].kind).toBe("module");
    expect(roots[0].totalSignalCount).toBe(7); // clk, rst_n + u_alu(3) + gen_lane(1) + u_axi_if(1)
    expect(roots[1].kind).toBe("package");

    const uDut = roots[0].children.find((c) => c.fullPath === "tb_top.u_dut");
    expect(uDut).toBeDefined();
    expect(uDut!.kind).toBe("instance");
    expect(uDut!.directSignals).toHaveLength(0);
    expect(uDut!.totalSignalCount).toBe(4);

    const uAlu = uDut!.children.find((c) => c.fullPath === "tb_top.u_dut.u_alu");
    const genLane = uDut!.children.find((c) => c.fullPath === "tb_top.u_dut.gen_lane[0]");
    const uIf = roots[0].children.find((c) => c.fullPath === "tb_top.u_axi_if");
    expect(uAlu?.kind).toBe("instance");
    expect(genLane?.kind).toBe("generate");
    expect(uIf?.kind).toBe("interface");
  });

  it("renders split Hierarchy Tree + Clean Signals Table with ZERO inline row buttons, multi-select, DnD, shortcuts & Portal context menu", () => {
    const onSelect = vi.fn();
    const onToggleWatch = vi.fn();
    const onAddSignals = vi.fn();
    const onRunCone = vi.fn();
    const onRunXOrigin = vi.fn();
    const onWhyValue = vi.fn();
    const onOpenForce = vi.fn();
    const onGoToSource = vi.fn();
    const onCopyPath = vi.fn();

    render(
      <DesignTree
        scopes={MULTI_SCOPE_FIXTURE}
        selectedSignal={null}
        c1={40}
        simAvailable={true}
        onSelectSignal={onSelect}
        onToggleWatch={onToggleWatch}
        onAddSignals={onAddSignals}
        onRunCone={onRunCone}
        onRunXOrigin={onRunXOrigin}
        onWhyValue={onWhyValue}
        onOpenForce={onOpenForce}
        onGoToSource={onGoToSource}
        onCopyPath={onCopyPath}
      />,
    );

    const hierTree = screen.getByTestId("design-hierarchy-tree");
    const signalsTable = screen.getByTestId("design-signals-table");

    // Nested scopes are rendered with SVG icons and can collapse/expand
    expect(within(hierTree).getByTestId("tree-scope-tb_top")).toBeInTheDocument();
    expect(within(hierTree).getByTestId("tree-scope-tb_top.u_dut")).toBeInTheDocument();
    expect(within(hierTree).getByTestId("tree-scope-tb_top.u_dut.u_alu")).toBeInTheDocument();
    expect(within(hierTree).getByTestId("tree-scope-tb_top.u_axi_if")).toHaveAttribute(
      "data-scope-kind",
      "interface",
    );
    expect(within(hierTree).getByTestId("tree-scope-tb_top").querySelector("svg")).not.toBeNull();

    // Collapse u_dut hides its children; expand restores them
    fireEvent.click(screen.getByTestId("tree-scope-toggle-tb_top.u_dut"));
    expect(screen.queryByTestId("tree-scope-tb_top.u_dut.u_alu")).not.toBeInTheDocument();
    fireEvent.click(screen.getByTestId("tree-scope-toggle-tb_top.u_dut"));
    expect(screen.getByTestId("tree-scope-tb_top.u_dut.u_alu")).toBeInTheDocument();

    // Click u_alu populates bottom Signals Table with u_alu's 3 signals
    fireEvent.click(screen.getByTestId("tree-scope-tb_top.u_dut.u_alu"));
    const opARow = within(signalsTable).getByTestId("tree-sig-tb_top.u_dut.u_alu.op_a");
    const resRow = within(signalsTable).getByTestId("tree-sig-tb_top.u_dut.u_alu.result");
    const valRow = within(signalsTable).getByTestId("tree-sig-tb_top.u_dut.u_alu.valid");

    // STRICTLY ZERO inline `<button>` elements inside any signal row (no `+`, `Cone`, `X?`, `W?`)
    for (const row of [opARow, resRow, valRow]) {
      expect(row.querySelectorAll("button")).toHaveLength(0);
    }
    expect(within(signalsTable).queryByRole("button", { name: /^Cone$/i })).toBeNull();
    expect(within(signalsTable).queryByRole("button", { name: /^X\?$/i })).toBeNull();
    expect(within(signalsTable).queryByRole("button", { name: /^W\?$/i })).toBeNull();

    // Multi-select: click op_a, Shift+Click valid -> selects all 3 signals -> drag sends all 3 with BOTH MIMEs
    fireEvent.click(opARow);
    fireEvent.click(valRow, { shiftKey: true });
    const dt = createDataTransfer();
    fireEvent.dragStart(resRow, { dataTransfer: dt });
    expect(JSON.parse(dt.getData(DND_SIGNAL_MIME))).toEqual([
      "tb_top.u_dut.u_alu.op_a",
      "tb_top.u_dut.u_alu.result",
      "tb_top.u_dut.u_alu.valid",
    ]);
    expect(JSON.parse(dt.getData(DND_SIGNALS_MIME))).toEqual([
      "tb_top.u_dut.u_alu.op_a",
      "tb_top.u_dut.u_alu.result",
      "tb_top.u_dut.u_alu.valid",
    ]);

    // Keyboard shortcuts on signals listbox: Enter adds selected, Ctrl+D traces driver cone
    const listbox = within(signalsTable).getByRole("listbox");
    fireEvent.click(resRow);
    fireEvent.keyDown(listbox, { key: "Enter" });
    expect(onAddSignals).toHaveBeenCalledWith(["tb_top.u_dut.u_alu.result"]);

    fireEvent.keyDown(listbox, { key: "d", ctrlKey: true });
    expect(onRunCone).toHaveBeenCalledWith("tb_top.u_dut.u_alu.result");

    // Right-click Portal context menu (`explorer-signal-context-menu`) mounted in document.body @ z-index 10000
    const openCtx = () => {
      fireEvent.contextMenu(resRow, { clientX: 140, clientY: 220 });
      const menu = screen.getByTestId("explorer-signal-context-menu");
      expect(menu.parentElement).toBe(document.body);
      expect(menu.style.zIndex).toBe("10000");
      return menu;
    };

    fireEvent.click(within(openCtx()).getByTestId("ctx-explorer-add-wave"));
    expect(onAddSignals).toHaveBeenLastCalledWith(["tb_top.u_dut.u_alu.result"]);

    fireEvent.click(within(openCtx()).getByTestId("ctx-explorer-cone"));
    expect(onRunCone).toHaveBeenCalledWith("tb_top.u_dut.u_alu.result");

    fireEvent.click(within(openCtx()).getByTestId("ctx-explorer-xorigin"));
    expect(onRunXOrigin).toHaveBeenCalledWith("tb_top.u_dut.u_alu.result");

    fireEvent.click(within(openCtx()).getByTestId("ctx-explorer-why"));
    expect(onWhyValue).toHaveBeenCalledWith("tb_top.u_dut.u_alu.result");

    fireEvent.click(within(openCtx()).getByTestId("ctx-explorer-force"));
    expect(onOpenForce).toHaveBeenCalledWith("tb_top.u_dut.u_alu.result");

    fireEvent.click(within(openCtx()).getByTestId("ctx-explorer-source"));
    expect(onGoToSource).toHaveBeenCalledWith("tb_top.u_dut.u_alu.result");

    fireEvent.click(within(openCtx()).getByTestId("ctx-explorer-copy"));
    expect(onCopyPath).toHaveBeenCalledWith("tb_top.u_dut.u_alu.result");

    // Filter input filters signals cleanly
    const filterInput = screen.getByTestId("explorer-signal-filter");
    fireEvent.change(filterInput, { target: { value: "op_a" } });
    expect(within(signalsTable).getByTestId("tree-sig-tb_top.u_dut.u_alu.op_a")).toBeInTheDocument();
    expect(within(signalsTable).queryByTestId("tree-sig-tb_top.u_dut.u_alu.valid")).toBeNull();
  });

  // ---------------------------------------------------------------------------
  // 5. RTL Source Pane responsive sub-toolbar structure
  // ---------------------------------------------------------------------------
  it("renders SourceView sub-toolbar branch pills, BP toggle, and live badge inside wrappable containers", () => {
    const onJumpBranch = vi.fn();
    const onToggleBp = vi.fn();
    render(
      <SourceView
        file="demo/x_origin_pipe.sv"
        text={"module x_origin_pipe;\n  always_ff @(posedge clk) begin\n    if (!rst_n) q <= 0;\n  end\nendmodule\n"}
        focusLine={3}
        sourceFiles={["demo/x_origin_pipe.sv"]}
        causalSignals={["x_origin_pipe.q"]}
        branchOutcomes={[
          {
            loc: "demo/x_origin_pipe.sv:3",
            kind: "if",
            condition: "!rst_n",
            evaluated: "0",
            taken: false,
          },
        ]}
        liveSignals={[]}
        breakpoints={[]}
        c1={16}
        onSelectFile={vi.fn()}
        onJumpBranch={onJumpBranch}
        onToggleLineBreakpoint={onToggleBp}
      />,
    );

    const bar = screen.getByTestId("source-bar");
    expect(within(bar).getByTestId("source-branch-pills")).toHaveTextContent("if(!rst_n)=F :3");
    expect(within(bar).getByTestId("source-toggle-bp-btn")).toHaveTextContent("○ BP :3");
    expect(within(bar).getByTestId("source-live-badge")).toHaveTextContent("line 3 · C1=16");

    fireEvent.click(within(bar).getByRole("button", { name: /if\(!rst_n\)=F/ }));
    expect(onJumpBranch).toHaveBeenCalledWith("demo/x_origin_pipe.sv", 3);
    fireEvent.click(screen.getByTestId("source-toggle-bp-btn"));
    expect(onToggleBp).toHaveBeenCalledWith("demo/x_origin_pipe.sv", 3);
  });
});
