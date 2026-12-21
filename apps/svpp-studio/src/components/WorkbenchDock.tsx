// Multi-Pane Docking Workspace (`dockview` `createDockview` + React portals)
// mirroring InFormal.app's WorkbenchDock with 3 presets:
// - `debug`: DesignTree (left) + TraceView (center-top) + SourceView/ConeSchematic (center-bottom) + Proposals/Copilot & Evidence (right)
// - `wave-source`: DesignTree (left) + TraceView (top) + SourceView (bottom)
// - `full`: All 6 panels docked simultaneously for wide monitors

import { useEffect, useRef, useState } from "react";
import { createPortal } from "react-dom";
import {
  createDockview,
  type DockviewApi,
  type GroupPanelPartInitParameters,
  type IContentRenderer,
  type ITabRenderer,
} from "dockview";
import "dockview/dist/styles/dockview.css";
import { registerDockviewApiForAutomation } from "../testing/studioAutomationBus";
import type { LayoutPreset } from "../types";

/** Map of workbench slot identifiers to React nodes portaled into Dockview panels. */
export interface DockSlots {
  tree: React.ReactNode;
  trace: React.ReactNode;
  source: React.ReactNode;
  schematic: React.ReactNode;
  proposals: React.ReactNode;
  evidence: React.ReactNode;
  coverage?: React.ReactNode;
  power?: React.ReactNode;
  assertions?: React.ReactNode;
  diagnostics?: React.ReactNode;
  breakpoints?: React.ReactNode;
  uvm?: React.ReactNode;
}

interface MountedPanel {
  id: string;
  slot: keyof DockSlots;
  element: HTMLElement;
}

function applyPresetLayout(api: DockviewApi, preset: LayoutPreset, showRight = false) {
  api.clear();
  if (preset === "wave-source") {
    const pTree = api.addPanel({
      id: "panel-tree",
      component: "slot",
      title: "svTree",
      params: { slot: "tree" },
    });
    const pTrace = api.addPanel({
      id: "panel-trace",
      component: "slot",
      title: "svWave",
      params: { slot: "trace" },
      position: { referencePanel: pTree, direction: "right" },
    });
    api.addPanel({
      id: "panel-source",
      component: "slot",
      title: "svSource",
      params: { slot: "source" },
      position: { referencePanel: pTrace, direction: "below" },
    });
    api.addPanel({
      id: "panel-evidence",
      component: "slot",
      title: "svConsole",
      params: { slot: "evidence" },
      position: { referencePanel: "panel-source", direction: "within" },
    });
    pTree.group.api.setSize({ width: 265 });
    pTrace.api.setActive();
  } else if (preset === "full") {
    const pTree = api.addPanel({
      id: "panel-tree",
      component: "slot",
      title: "svTree",
      params: { slot: "tree" },
    });
    const pTrace = api.addPanel({
      id: "panel-trace",
      component: "slot",
      title: "svWave",
      params: { slot: "trace" },
      position: { referencePanel: pTree, direction: "right" },
    });
    const pSource = api.addPanel({
      id: "panel-source",
      component: "slot",
      title: "svSource",
      params: { slot: "source" },
      position: { referencePanel: pTrace, direction: "below" },
    });
    api.addPanel({
      id: "panel-schematic",
      component: "slot",
      title: "svCone",
      params: { slot: "schematic" },
      position: { referencePanel: pSource, direction: "right" },
    });
    if (showRight) {
      const pProp = api.addPanel({
        id: "panel-proposals",
        component: "slot",
        title: "svAgent",
        params: { slot: "proposals" },
        position: { referencePanel: pTrace, direction: "right" },
      });
      api.addPanel({
        id: "panel-evidence",
        component: "slot",
        title: "svConsole",
        params: { slot: "evidence" },
        position: { referencePanel: pProp, direction: "below" },
      });
      pProp.group.api.setSize({ width: 340 });
    } else {
      api.addPanel({
        id: "panel-evidence",
        component: "slot",
        title: "svConsole",
        params: { slot: "evidence" },
        position: { referencePanel: pSource, direction: "within" },
      });
    }
    pTree.group.api.setSize({ width: 255 });
    pTrace.api.setActive();
  } else if (preset === "wide-wave") {
    // Wide-Wave EDA preset: top band (svTree | svSource | svCone [+ optional svAgent]),
    // bottom full-width band (svWave spanning 100% viewport width + svConsole).
    const pTree = api.addPanel({
      id: "panel-tree",
      component: "slot",
      title: "svTree",
      params: { slot: "tree" },
    });
    const pSource = api.addPanel({
      id: "panel-source",
      component: "slot",
      title: "svSource",
      params: { slot: "source" },
      position: { referencePanel: pTree, direction: "right" },
    });
    api.addPanel({
      id: "panel-schematic",
      component: "slot",
      title: "svCone",
      params: { slot: "schematic" },
      position: { referencePanel: pSource, direction: "right" },
    });
    if (showRight) {
      const pProp = api.addPanel({
        id: "panel-proposals",
        component: "slot",
        title: "svAgent",
        params: { slot: "proposals" },
        position: { referencePanel: "panel-schematic", direction: "right" },
      });
      pProp.group.api.setSize({ width: 320 });
    }
    const pTrace = api.addPanel({
      id: "panel-trace",
      component: "slot",
      title: "svWave",
      params: { slot: "trace" },
      position: { direction: "below" },
    });
    api.addPanel({
      id: "panel-evidence",
      component: "slot",
      title: "svConsole",
      params: { slot: "evidence" },
      position: { referencePanel: pSource, direction: "within" },
    });
    pTree.group.api.setSize({ width: 245 });
    pSource.api.setActive();
    pTrace.api.setActive();
  } else if (preset === "uvm") {
    // Focus Mode: UVM & RAL — svTree (left) | svUVM + svWave (top) | svSource + svConsole (bottom)
    const pTree = api.addPanel({
      id: "panel-tree",
      component: "slot",
      title: "svTree",
      params: { slot: "tree" },
    });
    const pUvm = api.addPanel({
      id: "panel-uvm",
      component: "slot",
      title: "svUVM",
      params: { slot: "uvm" },
      position: { referencePanel: pTree, direction: "right" },
    });
    api.addPanel({
      id: "panel-trace",
      component: "slot",
      title: "svWave",
      params: { slot: "trace" },
      position: { referencePanel: pUvm, direction: "within" },
    });
    if (showRight) {
      const pProp = api.addPanel({
        id: "panel-proposals",
        component: "slot",
        title: "svAgent",
        params: { slot: "proposals" },
        position: { referencePanel: pUvm, direction: "right" },
      });
      pProp.group.api.setSize({ width: 325 });
    }
    const pSource = api.addPanel({
      id: "panel-source",
      component: "slot",
      title: "svSource",
      params: { slot: "source" },
      position: { referencePanel: pUvm, direction: "below" },
    });
    api.addPanel({
      id: "panel-evidence",
      component: "slot",
      title: "svConsole",
      params: { slot: "evidence" },
      position: { referencePanel: pSource, direction: "within" },
    });
    pTree.group.api.setSize({ width: 250 });
    pSource.api.setActive();
    pUvm.api.setActive();
  } else if (preset === "signoff") {
    // Focus Mode: Signoff — svCov + svAssert + svPower + svDiag (top) over svSource + svConsole (bottom)
    const pCov = api.addPanel({
      id: "panel-coverage",
      component: "slot",
      title: "svCov",
      params: { slot: "coverage" },
    });
    const pAssert = api.addPanel({
      id: "panel-assertions",
      component: "slot",
      title: "svAssert",
      params: { slot: "assertions" },
      position: { referencePanel: pCov, direction: "right" },
    });
    api.addPanel({
      id: "panel-power",
      component: "slot",
      title: "svPower",
      params: { slot: "power" },
      position: { referencePanel: pCov, direction: "within" },
    });
    api.addPanel({
      id: "panel-diagnostics",
      component: "slot",
      title: "svDiag",
      params: { slot: "diagnostics" },
      position: { referencePanel: pAssert, direction: "within" },
    });
    if (showRight) {
      const pProp = api.addPanel({
        id: "panel-proposals",
        component: "slot",
        title: "svAgent",
        params: { slot: "proposals" },
        position: { referencePanel: pAssert, direction: "right" },
      });
      pProp.group.api.setSize({ width: 325 });
    }
    const pSource = api.addPanel({
      id: "panel-source",
      component: "slot",
      title: "svSource",
      params: { slot: "source" },
      position: { direction: "below" },
    });
    api.addPanel({
      id: "panel-evidence",
      component: "slot",
      title: "svConsole",
      params: { slot: "evidence" },
      position: { referencePanel: pSource, direction: "within" },
    });
    pSource.api.setActive();
    pAssert.api.setActive();
    pCov.api.setActive();
  } else if (preset === "whatif") {
    // Focus Mode: What-If & Replay — full-width svWave (top) over svDebug + svCone + svConsole (bottom)
    const pTrace = api.addPanel({
      id: "panel-trace",
      component: "slot",
      title: "svWave",
      params: { slot: "trace" },
    });
    if (showRight) {
      const pProp = api.addPanel({
        id: "panel-proposals",
        component: "slot",
        title: "svAgent",
        params: { slot: "proposals" },
        position: { referencePanel: pTrace, direction: "right" },
      });
      pProp.group.api.setSize({ width: 325 });
    }
    const pDebug = api.addPanel({
      id: "panel-breakpoints",
      component: "slot",
      title: "svDebug",
      params: { slot: "breakpoints" },
      position: { referencePanel: pTrace, direction: "below" },
    });
    const pCone = api.addPanel({
      id: "panel-schematic",
      component: "slot",
      title: "svCone",
      params: { slot: "schematic" },
      position: { referencePanel: pDebug, direction: "right" },
    });
    api.addPanel({
      id: "panel-evidence",
      component: "slot",
      title: "svConsole",
      params: { slot: "evidence" },
      position: { referencePanel: pCone, direction: "within" },
    });
    pDebug.api.setActive();
    pTrace.api.setActive();
  } else {
    // Default "debug" preset: svTree | svWave over (svSource / svCone / svConsole); svAgent right pane OFF unless toggled
    const pTree = api.addPanel({
      id: "panel-tree",
      component: "slot",
      title: "svTree",
      params: { slot: "tree" },
    });
    const pTrace = api.addPanel({
      id: "panel-trace",
      component: "slot",
      title: "svWave",
      params: { slot: "trace" },
      position: { referencePanel: pTree, direction: "right" },
    });
    if (showRight) {
      const pProposals = api.addPanel({
        id: "panel-proposals",
        component: "slot",
        title: "svAgent",
        params: { slot: "proposals" },
        position: { referencePanel: pTrace, direction: "right" },
      });
      pProposals.group.api.setSize({ width: 325 });
    }
    const pSource = api.addPanel({
      id: "panel-source",
      component: "slot",
      title: "svSource",
      params: { slot: "source" },
      position: { referencePanel: pTrace, direction: "below" },
    });
    api.addPanel({
      id: "panel-schematic",
      component: "slot",
      title: "svCone",
      params: { slot: "schematic" },
      position: { referencePanel: pSource, direction: "right" },
    });
    api.addPanel({
      id: "panel-evidence",
      component: "slot",
      title: "svConsole",
      params: { slot: "evidence" },
      position: { referencePanel: pSource, direction: "within" },
    });
    pTree.group.api.setSize({ width: 255 });
    pSource.api.setActive();
    pTrace.api.setActive();
  }
}

const PANEL_ALIAS: Record<string, string> = {
  waveform: "panel-trace",
  trace: "panel-trace",
  svwave: "panel-trace",
  hierarchy: "panel-tree",
  tree: "panel-tree",
  svtree: "panel-tree",
  source: "panel-source",
  svsource: "panel-source",
  cone: "panel-schematic",
  schematic: "panel-schematic",
  svcone: "panel-schematic",
  proposals: "panel-proposals",
  copilot: "panel-proposals",
  svagent: "panel-proposals",
  console: "panel-evidence",
  evidence: "panel-evidence",
  svconsole: "panel-evidence",
  coverage: "panel-coverage",
  svcov: "panel-coverage",
  power: "panel-power",
  svpower: "panel-power",
  assertions: "panel-assertions",
  svassert: "panel-assertions",
  diagnostics: "panel-diagnostics",
  svdiag: "panel-diagnostics",
  breakpoints: "panel-breakpoints",
  svdebug: "panel-breakpoints",
  uvm: "panel-uvm",
  ral: "panel-uvm",
  svuvm: "panel-uvm",
};

const DYNAMIC_PANEL_META: Record<string, { slot: keyof DockSlots; title: string }> = {
  "panel-coverage": { slot: "coverage", title: "svCov" },
  "panel-power": { slot: "power", title: "svPower" },
  "panel-assertions": { slot: "assertions", title: "svAssert" },
  "panel-diagnostics": { slot: "diagnostics", title: "svDiag" },
  "panel-breakpoints": { slot: "breakpoints", title: "svDebug" },
  "panel-uvm": { slot: "uvm", title: "svUVM" },
};

/**
 * Removes any stale Dockview drag-and-drop overlay elements or classes left
 * behind after cancelled pane drags.
 *
 * @param root - Root DOM container or `document` to clean.
 * @returns Number of orphaned overlay elements removed.
 */
export function clearOrphanedDockviewDropzones(root: HTMLElement | Document | null = document): number {
  if (!root) return 0;
  let removed = 0;
  const overlaySelectors = [
    ".dv-drop-target-container",
    ".dv-drop-target-dropzone",
    ".dv-drop-target-selection",
    ".dv-drop-target-anchor",
    ".dv-dnd-compass",
    ".dv-dnd-compass-edge-preview",
  ].join(", ");

  for (const el of Array.from(root.querySelectorAll(overlaySelectors))) {
    el.remove();
    removed += 1;
  }

  const staleClasses = ["dv-drop-target", "dv-tab-dragging", "dv-dragged", "dv-tab-ghost-drag"];
  for (const cls of staleClasses) {
    if (root instanceof HTMLElement) {
      root.classList.remove(cls);
    }
    for (const el of Array.from(root.querySelectorAll(`.${cls}`))) {
      el.classList.remove(cls);
    }
  }
  return removed;
}

/** Visibility flags for the left (`svTree`), bottom (`svSource`/`svCone`), and right (`svAgent`) dock regions. */
export interface PaneVisibility {
  left: boolean;
  bottom: boolean;
  right: boolean;
}

/**
 * Multi-pane Dockview workspace host managing layout presets, pane visibility
 * transitions, and React portal mounts for all SV++ tool views.
 */
export function WorkbenchDock({
  preset,
  slots,
  dark,
  activePanel,
  paneVisibility,
}: {
  preset: LayoutPreset;
  slots: DockSlots;
  dark: boolean;
  activePanel?: string | null;
  paneVisibility?: PaneVisibility;
}) {
  const hostRef = useRef<HTMLDivElement>(null);
  const apiRef = useRef<DockviewApi | null>(null);
  const appliedPreset = useRef<string | null>(null);
  const prevVisRef = useRef<PaneVisibility>({
    left: paneVisibility?.left ?? true,
    bottom: paneVisibility?.bottom ?? true,
    right: paneVisibility?.right ?? false,
  });
  const [panels, setPanels] = useState<MountedPanel[]>([]);

  useEffect(() => {
    const host = hostRef.current;
    if (!host) return;
    const api = createDockview(host, {
      theme: { name: "svpp", className: "dockview-theme-svpp" },
      defaultTabComponent: "clean",
      createTabComponent: (): ITabRenderer => {
        const el = document.createElement("span");
        el.className = "dv-clean-tab-label";
        return {
          element: el,
          init(parameters) {
            el.textContent = parameters.title;
          },
        };
      },
      createComponent: (opts): IContentRenderer => {
        const el = document.createElement("div");
        el.className = "dock-slot-panel";
        let slotKey: keyof DockSlots = "trace";
        return {
          element: el,
          init(parameters: GroupPanelPartInitParameters) {
            slotKey = (parameters.params as { slot?: keyof DockSlots })?.slot ?? "trace";
            setPanels((prev) => [
              ...prev.filter((p) => p.id !== opts.id),
              { id: opts.id, slot: slotKey, element: el },
            ]);
          },
          dispose() {
            setPanels((prev) => prev.filter((p) => p.id !== opts.id));
          },
        };
      },
    });
    apiRef.current = api;
    registerDockviewApiForAutomation(api);
    appliedPreset.current = preset;
    applyPresetLayout(api, preset, paneVisibility?.right ?? false);

    // Safety cleanup so cancelled / cross-window / Escape drags can NEVER leave
    // an orphaned Dockview dropzone box stuck over any pane OR desync Dockview's
    // internal Droptarget.targetElement / DropTargetAnchorContainer._model state.
    let dragActive = false;
    let dispatchingSynthetic = false;
    let rafId: number | null = null;
    let timerId: ReturnType<typeof setTimeout> | null = null;
    let dragSourceTarget: EventTarget | null = null;
    const enteredTargets = new Set<EventTarget>();

    const notifyDockviewDragCancel = (notifyDragSource: boolean) => {
      const targets = Array.from(enteredTargets);
      enteredTargets.clear();
      const sourceToEnd = notifyDragSource ? dragSourceTarget : null;
      if (notifyDragSource) dragSourceTarget = null;
      if (targets.length === 0 && !sourceToEnd) return;

      dispatchingSynthetic = true;
      try {
        for (const target of targets) {
          try {
            // 1. Dispatch bubbling `dragleave` so DragAndDropObserver clears `this.target`
            //    and Droptarget resets `this._state = undefined` (preventing `_onDrop`).
            target.dispatchEvent(new Event("dragleave", { bubbles: true }));
            // 2. Now that `this._state` is undefined, dispatch bubbling `dragend` so
            //    Droptarget synchronously runs `removeDropTarget()` and
            //    `DropTargetAnchorContainer.clear()` (resetting `this._model = undefined`).
            target.dispatchEvent(new Event("dragend", { bubbles: true }));
          } catch {
            // ignore detached/exotic targets
          }
        }
        if (sourceToEnd && !targets.includes(sourceToEnd)) {
          try {
            sourceToEnd.dispatchEvent(new Event("dragend", { bubbles: true }));
          } catch {
            // ignore detached/exotic targets
          }
        }
      } finally {
        dispatchingSynthetic = false;
      }
    };

    const cancelScheduledCleanup = () => {
      if (rafId !== null) {
        cancelAnimationFrame(rafId);
        rafId = null;
      }
      if (timerId !== null) {
        clearTimeout(timerId);
        timerId = null;
      }
    };

    const scheduleCleanup = (immediate = false) => {
      dragActive = false;
      cancelScheduledCleanup();
      if (immediate) {
        notifyDockviewDragCancel(true);
        clearOrphanedDockviewDropzones(host);
      }
      rafId = requestAnimationFrame(() => {
        rafId = null;
        if (!dragActive) {
          notifyDockviewDragCancel(false);
          clearOrphanedDockviewDropzones(host);
        }
      });
      timerId = setTimeout(() => {
        timerId = null;
        if (!dragActive) {
          notifyDockviewDragCancel(false);
          clearOrphanedDockviewDropzones(host);
        }
      }, 60);
    };

    const onDragEnterCapture = (e: DragEvent) => {
      if (e.target) {
        enteredTargets.add(e.target);
      }
    };
    const onDragStart = (e: DragEvent) => {
      dragActive = true;
      dragSourceTarget = e.target;
      enteredTargets.clear();
      cancelScheduledCleanup();
    };
    const onDragFinish = () => {
      if (dispatchingSynthetic) return;
      dragSourceTarget = null;
      scheduleCleanup(false);
    };
    const onWindowBlur = () => scheduleCleanup(true);
    const onKeyDown = (e: KeyboardEvent) => {
      if (e.key === "Escape") {
        scheduleCleanup(true);
        return;
      }
      // Keyboard tab switching inside active Dockview group: Ctrl+PageUp/PageDown or ⌘⇧[/]
      const mod = e.metaKey || e.ctrlKey;
      const isPrevTab =
        (e.ctrlKey && e.key === "PageUp") || (mod && e.shiftKey && (e.key === "[" || e.key === "{"));
      const isNextTab =
        (e.ctrlKey && e.key === "PageDown") || (mod && e.shiftKey && (e.key === "]" || e.key === "}"));
      if ((isPrevTab || isNextTab) && apiRef.current) {
        const dockApi = apiRef.current;
        const activeGroup = dockApi.activeGroup ?? dockApi.groups[0];
        const groupPanels = activeGroup?.panels ?? [];
        if (groupPanels.length > 1) {
          e.preventDefault();
          const curId = activeGroup.activePanel?.id;
          const idx = Math.max(0, groupPanels.findIndex((p) => p.id === curId));
          const delta = isNextTab ? 1 : -1;
          const next = groupPanels[(idx + delta + groupPanels.length) % groupPanels.length];
          next?.api.setActive();
        }
      }
    };

    host.addEventListener("dragenter", onDragEnterCapture, true);
    window.addEventListener("dragstart", onDragStart, true);
    window.addEventListener("dragend", onDragFinish);
    window.addEventListener("drop", onDragFinish);
    window.addEventListener("blur", onWindowBlur);
    window.addEventListener("keydown", onKeyDown, true);

    return () => {
      cancelScheduledCleanup();
      enteredTargets.clear();
      host.removeEventListener("dragenter", onDragEnterCapture, true);
      window.removeEventListener("dragstart", onDragStart, true);
      window.removeEventListener("dragend", onDragFinish);
      window.removeEventListener("drop", onDragFinish);
      window.removeEventListener("blur", onWindowBlur);
      window.removeEventListener("keydown", onKeyDown, true);
      registerDockviewApiForAutomation(null);
      api.dispose();
      apiRef.current = null;
      setPanels([]);
    };
  }, []);

  useEffect(() => {
    if (apiRef.current && appliedPreset.current !== preset) {
      appliedPreset.current = preset;
      const keepRight = paneVisibility?.right ?? false;
      applyPresetLayout(apiRef.current, preset, keepRight);
      prevVisRef.current = { left: true, bottom: true, right: keepRight };
    }
  }, [preset]);

  useEffect(() => {
    const api = apiRef.current;
    if (!api || !paneVisibility) return;
    const prev = prevVisRef.current;
    prevVisRef.current = { ...paneVisibility };

    if (prev.left !== paneVisibility.left) {
      const pTree = api.getPanel("panel-tree");
      if (!paneVisibility.left && pTree) {
        pTree.api.close();
      } else if (paneVisibility.left && !pTree) {
        const added = api.addPanel({
          id: "panel-tree",
          component: "slot",
          title: "svTree",
          params: { slot: "tree" },
          position: { direction: "left" },
        });
        added.group.api.setSize({ width: 255 });
      }
    }

    if (prev.right !== paneVisibility.right) {
      const pProp = api.getPanel("panel-proposals");
      if (!paneVisibility.right && pProp) {
        pProp.api.close();
      } else if (paneVisibility.right && !pProp) {
        const added = api.addPanel({
          id: "panel-proposals",
          component: "slot",
          title: "svAgent",
          params: { slot: "proposals" },
          position: { direction: "right" },
        });
        added.group.api.setSize({ width: 325 });
      }
    }

    if (prev.bottom !== paneVisibility.bottom) {
      const bottomIds = ["panel-source", "panel-schematic", "panel-evidence"];
      if (!paneVisibility.bottom) {
        for (const id of bottomIds) {
          api.getPanel(id)?.api.close();
        }
      } else if (!api.getPanel("panel-source")) {
        const refTrace = api.getPanel("panel-trace");
        const pSource = api.addPanel({
          id: "panel-source",
          component: "slot",
          title: "svSource",
          params: { slot: "source" },
          position: refTrace ? { referencePanel: refTrace, direction: "below" } : { direction: "below" },
        });
        if (!api.getPanel("panel-schematic")) {
          api.addPanel({
            id: "panel-schematic",
            component: "slot",
            title: "svCone",
            params: { slot: "schematic" },
            position: { referencePanel: pSource, direction: "right" },
          });
        }
        if (!api.getPanel("panel-evidence")) {
          api.addPanel({
            id: "panel-evidence",
            component: "slot",
            title: "svConsole",
            params: { slot: "evidence" },
            position: { referencePanel: pSource, direction: "within" },
          });
        }
        pSource.api.setActive();
      }
    }
  }, [paneVisibility]);

  useEffect(() => {
    if (!activePanel || !apiRef.current) return;
    const panelId = PANEL_ALIAS[activePanel.toLowerCase()];
    if (!panelId) return;
    let target = apiRef.current.getPanel(panelId);
    if (!target) {
      const meta = DYNAMIC_PANEL_META[panelId];
      if (meta) {
        const refPanel =
          apiRef.current.getPanel("panel-evidence") ??
          apiRef.current.getPanel("panel-source") ??
          apiRef.current.getPanel("panel-trace");
        target = apiRef.current.addPanel({
          id: panelId,
          component: "slot",
          title: meta.title,
          params: { slot: meta.slot },
          position: refPanel ? { referencePanel: refPanel, direction: "within" } : undefined,
        });
      }
    }
    target?.api.setActive();
  }, [activePanel]);

  return (
    <>
      <div
        ref={hostRef}
        className={`workbench-dockview dockview-theme-svpp ${dark ? "dockview-svpp-dark" : "dockview-svpp-light"}`}
        data-testid="dockview-workspace"
        data-preset={preset}
      />
      {panels.map((p) => createPortal(slots[p.slot], p.element, p.id))}
    </>
  );
}
