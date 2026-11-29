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

function applyPresetLayout(api: DockviewApi, preset: LayoutPreset) {
  api.clear();
  if (preset === "wave-source") {
    const pTree = api.addPanel({
      id: "panel-tree",
      component: "slot",
      title: "Design Tree",
      params: { slot: "tree" },
    });
    const pTrace = api.addPanel({
      id: "panel-trace",
      component: "slot",
      title: "Waveform Trace",
      params: { slot: "trace" },
      position: { referencePanel: pTree, direction: "right" },
    });
    api.addPanel({
      id: "panel-source",
      component: "slot",
      title: "RTL Source",
      params: { slot: "source" },
      position: { referencePanel: pTrace, direction: "below" },
    });
    api.addPanel({
      id: "panel-evidence",
      component: "slot",
      title: "Evidence & Console",
      params: { slot: "evidence" },
      position: { referencePanel: "panel-source", direction: "within" },
    });
    pTree.group.api.setSize({ width: 265 });
    pTrace.api.setActive();
  } else if (preset === "full") {
    const pTree = api.addPanel({
      id: "panel-tree",
      component: "slot",
      title: "Design Tree",
      params: { slot: "tree" },
    });
    const pTrace = api.addPanel({
      id: "panel-trace",
      component: "slot",
      title: "Waveform Trace",
      params: { slot: "trace" },
      position: { referencePanel: pTree, direction: "right" },
    });
    const pProp = api.addPanel({
      id: "panel-proposals",
      component: "slot",
      title: "Copilot",
      params: { slot: "proposals" },
      position: { referencePanel: pTrace, direction: "right" },
    });
    const pSource = api.addPanel({
      id: "panel-source",
      component: "slot",
      title: "RTL Source",
      params: { slot: "source" },
      position: { referencePanel: pTrace, direction: "below" },
    });
    api.addPanel({
      id: "panel-schematic",
      component: "slot",
      title: "Causal Schematic",
      params: { slot: "schematic" },
      position: { referencePanel: pSource, direction: "right" },
    });
    api.addPanel({
      id: "panel-evidence",
      component: "slot",
      title: "Evidence & Console",
      params: { slot: "evidence" },
      position: { referencePanel: pProp, direction: "below" },
    });
    pTree.group.api.setSize({ width: 255 });
    pProp.group.api.setSize({ width: 340 });
    pTrace.api.setActive();
  } else {
    // Default "debug" preset: DesignTree | TraceView over (SourceView / Schematic / Evidence) | Proposals & Copilot
    const pTree = api.addPanel({
      id: "panel-tree",
      component: "slot",
      title: "Design Tree",
      params: { slot: "tree" },
    });
    const pTrace = api.addPanel({
      id: "panel-trace",
      component: "slot",
      title: "Waveform Trace",
      params: { slot: "trace" },
      position: { referencePanel: pTree, direction: "right" },
    });
    const pProposals = api.addPanel({
      id: "panel-proposals",
      component: "slot",
      title: "Copilot",
      params: { slot: "proposals" },
      position: { referencePanel: pTrace, direction: "right" },
    });
    const pSource = api.addPanel({
      id: "panel-source",
      component: "slot",
      title: "RTL Source",
      params: { slot: "source" },
      position: { referencePanel: pTrace, direction: "below" },
    });
    api.addPanel({
      id: "panel-schematic",
      component: "slot",
      title: "Causal Schematic",
      params: { slot: "schematic" },
      position: { referencePanel: pSource, direction: "right" },
    });
    api.addPanel({
      id: "panel-evidence",
      component: "slot",
      title: "Evidence & Console",
      params: { slot: "evidence" },
      position: { referencePanel: pSource, direction: "within" },
    });
    pTree.group.api.setSize({ width: 255 });
    pProposals.group.api.setSize({ width: 325 });
    pSource.api.setActive();
    pTrace.api.setActive();
  }
}

const PANEL_ALIAS: Record<string, string> = {
  waveform: "panel-trace",
  trace: "panel-trace",
  hierarchy: "panel-tree",
  tree: "panel-tree",
  source: "panel-source",
  cone: "panel-schematic",
  schematic: "panel-schematic",
  proposals: "panel-proposals",
  copilot: "panel-proposals",
  console: "panel-evidence",
  evidence: "panel-evidence",
  coverage: "panel-coverage",
  power: "panel-power",
  assertions: "panel-assertions",
  diagnostics: "panel-diagnostics",
  breakpoints: "panel-breakpoints",
  uvm: "panel-uvm",
  ral: "panel-uvm",
};

const DYNAMIC_PANEL_META: Record<string, { slot: keyof DockSlots; title: string }> = {
  "panel-coverage": { slot: "coverage", title: "Coverage & UCIS" },
  "panel-power": { slot: "power", title: "UPF 3.1 Power" },
  "panel-assertions": { slot: "assertions", title: "SVA Assertions" },
  "panel-diagnostics": { slot: "diagnostics", title: "Diagnostics" },
  "panel-breakpoints": { slot: "breakpoints", title: "Breakpoints & Forces" },
  "panel-uvm": { slot: "uvm", title: "UVM & RAL" },
};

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

export interface PaneVisibility {
  left: boolean;
  bottom: boolean;
  right: boolean;
}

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
  const prevVisRef = useRef<PaneVisibility>({ left: true, bottom: true, right: true });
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
    applyPresetLayout(api, preset);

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
      applyPresetLayout(apiRef.current, preset);
      prevVisRef.current = { left: true, bottom: true, right: true };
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
          title: "Design Tree",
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
          title: "Copilot",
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
          title: "RTL Source",
          params: { slot: "source" },
          position: refTrace ? { referencePanel: refTrace, direction: "below" } : { direction: "below" },
        });
        if (!api.getPanel("panel-schematic")) {
          api.addPanel({
            id: "panel-schematic",
            component: "slot",
            title: "Causal Schematic",
            params: { slot: "schematic" },
            position: { referencePanel: pSource, direction: "right" },
          });
        }
        if (!api.getPanel("panel-evidence")) {
          api.addPanel({
            id: "panel-evidence",
            component: "slot",
            title: "Evidence & Console",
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
          apiRef.current.getPanel("panel-source") ??
          apiRef.current.getPanel("panel-evidence") ??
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
