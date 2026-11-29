// =============================================================================
// apps/svpp-studio/scripts/e2e/feature_matrix.mjs
// Layer 2 & Layer 3 Exhaustive 1:1 Feature-to-Test Verification Matrix
// =============================================================================
// Covers EVERY SV++ Studio UI feature with real pointer events (CDP
// Input.dispatchMouseEvent / Input.dispatchKeyEvent), elementFromPoint
// occlusion checks, strict legacy inline-button bans, Dockview DnD hygiene,
// VCS/Verdi waveform gestures, strict SV timescale quantization, canvas pixel
// probes, markers, search, analog mode, and live C++23 kernel RPCs.
// =============================================================================

import { assert, sleep } from "./cdp_client.mjs";
import { assertNoButtonCollisions, assertNoOrphanedDropzones } from "./layout_audit.mjs";
import { analyzePngColorDiversity } from "./visual_regression.mjs";

// -----------------------------------------------------------------------------
// Pure Helpers (unit-tested directly via node --test)
// -----------------------------------------------------------------------------

/**
 * Strictly validates that `value` is an exact integer multiple of `precisionStep`
 * (within floating-point epsilon), rejecting sub-precision fractional drift
 * such as `16.37` when `precisionStep === 1`.
 */
export function isQuantizedToTimescale(value, precisionStep = 1, epsilon = 1e-6) {
  const v = Number(value);
  const step = Number(precisionStep);
  if (!Number.isFinite(v) || !Number.isFinite(step) || step <= 0) return false;
  const ratio = v / step;
  return Math.abs(ratio - Math.round(ratio)) <= epsilon;
}

/**
 * Parses a numeric cursor timestamp from cursor pill text like "C1:16",
 * "C1: 16 ns", "C2:40ps", or "Δ:24". Returns null if unset ("—").
 */
export function parseCursorPillValue(text) {
  if (typeof text !== "string") return null;
  const m = text.match(/[:=]\s*(-?\d+(?:\.\d+)?)/);
  if (!m) return null;
  const n = Number(m[1]);
  return Number.isFinite(n) ? n : null;
}

/**
 * Canonical 1:1 Feature-to-Test Coverage Matrix (52 verified UI features).
 * Referenced by docs/testing/UI_TESTING_METHODOLOGY.md and JSON reports.
 */
export const FEATURE_COVERAGE_MATRIX = [
  // MenuBar & Portal Occlusion (7)
  { id: "F-01", suite: "menubar", layer: "L2", feature: "MenuBar: File dropdown Portal & 5-point unoccluded hit-test" },
  { id: "F-02", suite: "menubar", layer: "L2", feature: "MenuBar: Demos dropdown Portal & 5-point unoccluded hit-test" },
  { id: "F-03", suite: "menubar", layer: "L2", feature: "MenuBar: View dropdown Portal & 5-point unoccluded hit-test (Light & Dark)" },
  { id: "F-04", suite: "menubar", layer: "L2", feature: "MenuBar: Evidence dropdown Portal & 5-point unoccluded hit-test" },
  { id: "F-05", suite: "menubar", layer: "L2", feature: "MenuBar: Help dropdown Portal & 5-point unoccluded hit-test" },
  { id: "F-06", suite: "menubar", layer: "L2", feature: "MenuBar: Real click menu actions (Demo switch, Theme, Evidence, Shortcuts)" },
  { id: "F-07", suite: "menubar", layer: "L2", feature: "MenuBar: Escape dismiss & viewport-edge clamping" },

  // VCS/Xcelium Design Explorer & Clean Row Ban (8)
  { id: "F-08", suite: "explorer", layer: "L2", feature: "Explorer: Collapsible Design Hierarchy Tree (design-hierarchy-tree)" },
  { id: "F-09", suite: "explorer", layer: "L2", feature: "Explorer: Scope expand/collapse & selection populates Signals Table" },
  { id: "F-10", suite: "explorer", layer: "L2", feature: "Explorer: Clean Signals Table (design-signals-table) with Name/Width/Value" },
  { id: "F-11", suite: "explorer", layer: "L2", feature: "Explorer: Instant signal filter search box (explorer-signal-filter)" },
  { id: "F-12", suite: "explorer", layer: "L2", feature: "Explorer: STRICT ban on legacy inline Cone/W?/X?/+ row buttons" },
  { id: "F-13", suite: "explorer", layer: "L2", feature: "Waveform: STRICT ban on legacy inline C/X/↑/↓/× trace row buttons" },
  { id: "F-14", suite: "explorer", layer: "L2", feature: "Explorer: Portal right-click context menu unoccluded hit-test" },
  { id: "F-15", suite: "explorer", layer: "L2", feature: "Explorer: Context menu actions (Trace Driver Cone, Find X-Origin, Add to Wave)" },

  // Dockview Pane Rearrange & DnD Hygiene (5)
  { id: "F-16", suite: "dnd", layer: "L2", feature: "Dockview: Real tab drag-rearrange leaves ZERO orphaned dropzones" },
  { id: "F-17", suite: "dnd", layer: "L2", feature: "Dockview: Real tab drag cancelled via Escape leaves ZERO orphaned dropzones" },
  { id: "F-18", suite: "dnd", layer: "L2", feature: "DnD: Explorer signal -> Waveform drop restores trace cleanly" },
  { id: "F-19", suite: "dnd", layer: "L2", feature: "DnD: Explorer drag cancelled via Escape leaves ZERO orphaned dropzones" },
  { id: "F-20", suite: "dnd", layer: "L2", feature: "DnD: Waveform vertical trace reorder leaves ZERO orphaned dropzones" },

  // VCS/Verdi Waveform, Canvas Geometry & Pixel Verification (15)
  { id: "F-21", suite: "waveform", layer: "L3", feature: "Canvas: Non-zero DPR-scaled bitmap & non-blank multi-color waveform render" },
  { id: "F-22", suite: "waveform", layer: "L3", feature: "Timescale: Single-click C1 strictly quantized to SV precision step (no fractional drift)" },
  { id: "F-23", suite: "waveform", layer: "L3", feature: "Timescale: Shift+Click C2 strictly quantized with live Δt readout" },
  { id: "F-24", suite: "waveform", layer: "L3", feature: "Waveform: Left-to-right real drag displays rubber-band box (wave-zoom-box)" },
  { id: "F-25", suite: "waveform", layer: "L3", feature: "Waveform: Left-to-right drag zooms into quantized [t0, t1] window" },
  { id: "F-26", suite: "waveform", layer: "L2", feature: "Waveform: Zoom Back ([ / wave-zoom-back) restores prior window from stack" },
  { id: "F-27", suite: "waveform", layer: "L2", feature: "Waveform: Right-to-left real drag (VCS/Verdi gesture) zooms full [0, end_time]" },
  { id: "F-28", suite: "waveform", layer: "L2", feature: "Waveform: Scroll wheel cursor-anchored zoom & F fit-all shortcut" },
  { id: "F-29", suite: "waveform", layer: "L2", feature: "Markers: Drop named marker (M / wave-add-marker) & unoccluded ruler flag" },
  { id: "F-30", suite: "waveform", layer: "L2", feature: "Markers: Click marker flag / panel jumps C1 directly to marker timestamp" },
  { id: "F-31", suite: "waveform", layer: "L2", feature: "Markers: Markers panel CRUD (list, delete) & .svppw layout save/load roundtrip" },
  { id: "F-32", suite: "waveform", layer: "L2", feature: "Search: Value / Edge / X-Z search bar jumps C1 to quantized transition" },
  { id: "F-33", suite: "waveform", layer: "L2", feature: "Trace Context Menu: Portal unoccluded Radix switch (Hex->Dec->Hex, no double prefix)" },
  { id: "F-34", suite: "waveform", layer: "L3", feature: "Analog Mode: Toggle Analog via context menu changes rendered canvas pixels" },
  { id: "F-35", suite: "waveform", layer: "L2", feature: "Waveform: Snap-to-Edge toggle & Delta-Cycle popover unoccluded inspection" },

  // Responsive Layout, Narrow Panes & 3-Theme Sweep (6)
  { id: "F-36", suite: "layout", layer: "L2", feature: "Layout: Light theme @ 1024x680, 1440x900, 1920x1080 zero collisions/clips" },
  { id: "F-37", suite: "layout", layer: "L2", feature: "Layout: Dark theme @ 1024x680, 1440x900, 1920x1080 zero collisions/clips" },
  { id: "F-38", suite: "layout", layer: "L2", feature: "Layout: Hi-Con theme @ 1024x680, 1440x900, 1920x1080 zero collisions/clips" },
  { id: "F-39", suite: "layout", layer: "L2", feature: "Narrow Pane: Copilot resized to 220px/280px zero header & composer overlaps" },
  { id: "F-40", suite: "layout", layer: "L2", feature: "Narrow Pane: RTL Source resized to 240px/280px zero bar pill overlaps/clips" },
  { id: "F-41", suite: "layout", layer: "L2", feature: "Narrow Pane: Design Explorer resized to 220px/260px zero bar overlaps/clips" },

  // Full Workbench Controls & Live C++23 Kernel RPCs (9)
  { id: "F-42", suite: "workbench", layer: "L2", feature: "Sim Transport: Reset, Step Δ, Step Time, Run +50t, Run to End live kernel clock" },
  { id: "F-43", suite: "workbench", layer: "L2", feature: "Toolbar: Zoom In/Out/Fit, Theme cycle toggle, Command Palette, Shortcut Sheet" },
  { id: "F-44", suite: "workbench", layer: "L2", feature: "Demo Switcher: X-Origin Pipe, Sync Counter, Tri-State Bus clean reload" },
  { id: "F-45", suite: "workbench", layer: "L2", feature: "Panel: Coverage & UCIS panel render + zero button collisions" },
  { id: "F-46", suite: "workbench", layer: "L2", feature: "Panel: UPF 3.1 Power panel render + zero button collisions" },
  { id: "F-47", suite: "workbench", layer: "L2", feature: "Panel: SVA Assertions panel render + zero button collisions" },
  { id: "F-48", suite: "workbench", layer: "L2", feature: "Panel: Compiler Diagnostics panel render + zero button collisions" },
  { id: "F-49", suite: "workbench", layer: "L2", feature: "Breakpoints: Add/Toggle/Delete @25 verified via live C++23 /rpc/breakpoints" },
  { id: "F-50", suite: "workbench", layer: "L2", feature: "Force/Release: Live force 8'hAA & release verified via /rpc/get_workspace_summary" },

  // Layer 4 Visual Regression & Runtime Hygiene (2)
  { id: "F-51", suite: "visual", layer: "L4", feature: "Visual Regression: 6 canonical PNGs (Graphite Light/Dark/Hi-Con, Menu, Narrow Copilot, Wave)" },
  { id: "F-52", suite: "workbench", layer: "L2", feature: "Runtime Hygiene: ZERO console.error & ZERO uncaught page exceptions" },

  // Complex Operations, Automation Bus, Focus Contracts & Motion (6)
  { id: "F-53", suite: "complex", layer: "L2", feature: "Automation Bus: window.__SVPP_STUDIO__ typed dispatch, Dockview snapshot & Canvas2D audit" },
  { id: "F-54", suite: "complex", layer: "L2", feature: "Cmd+K Command Center: focus trap, fuzzy search execution & exact Escape focus restoration" },
  { id: "F-55", suite: "complex", layer: "L2", feature: "IDE 3-Pane Toggles: Cmd+B / Cmd+J / Opt+Cmd+B & toolbar buttons preserve zero collisions" },
  { id: "F-56", suite: "complex", layer: "L3", feature: "VaporView Keys 1-6 & 0: live per-signal color override with zero Canvas2D NaN violations" },
  { id: "F-57", suite: "complex", layer: "L2", feature: "Portal Context Menu: edge-row right-click viewport clamping within [0,W]x[0,H]" },
  { id: "F-58", suite: "complex", layer: "L2", feature: "Floating Toast: bottom-center status toast causes 0px workbench layout shift & dismisses" },

  // Real Chunk-by-Chunk HTTP SSE AI Agent Streaming (4)
  { id: "F-59", suite: "sse", layer: "L2", feature: "Copilot Live Discovery: mock Ollama /api/tags + /api/ps + /api/show populates model picker" },
  { id: "F-60", suite: "sse", layer: "L2", feature: "Copilot Live Tool-Call SSE: find_x_origin execution card + expandable svpp.evidence/1" },
  { id: "F-61", suite: "sse", layer: "L2", feature: "Copilot Live Cancellation: Stop button aborts open stream with zero stuck streaming pills" },
  { id: "F-62", suite: "sse", layer: "L2", feature: "Copilot Error Recovery: abrupt mid-stream server drop recovers gracefully without crash" },

  // Deterministic Seeded Model-Based UI Fuzzer (3)
  { id: "F-63", suite: "fuzz", layer: "L3", feature: "Model-Based Fuzzer: seeded 32-step randomized multi-pane/theme/zoom/color walk" },
  { id: "F-64", suite: "fuzz", layer: "L3", feature: "Continuous Invariant Oracle: 0 Canvas2D NaN violations & 0 invalid Dockview rects per step" },
  { id: "F-65", suite: "fuzz", layer: "L3", feature: "Fuzzer Hygiene: 0 orphaned dropzones & 0 toolbar button collisions across random resizes" },

  // GUI <-> CLI <-> C++23 Kernel Differential Parity (3)
  { id: "F-66", suite: "parity", layer: "L3", feature: "GUI<->CLI Parity: sv++ inspect signal inventory, widths, values & X-flags match Studio RPC" },
  { id: "F-67", suite: "parity", layer: "L3", feature: "GUI<->CLI Parity: sv++ x-origin causal root matches Studio run_x_origin evidence packet" },
  { id: "F-68", suite: "parity", layer: "L3", feature: "Kernel Hot-Reload Hygiene: 3 consecutive load_file cycles preserve identical state (0 leaks)" },

  // Phase 3A/3B: Live `sv++ studio` Remote CLI, WCP v0, Interchange, Verdi Cross-Probe & SVA/UPF Overlays (8)
  { id: "F-69", suite: "phase3", layer: "L3", feature: "Remote CLI + WCP SSE: `sv++ studio cursor` live-syncs C1/C2 cursors in Chromium" },
  { id: "F-70", suite: "phase3", layer: "L3", feature: "Remote CLI + WCP SSE: `sv++ studio color` live-recolors waveform track via wcp_signal_color" },
  { id: "F-71", suite: "phase3", layer: "L3", feature: "Workspace Hot-Reload: `sv++ studio reload` preserves watched signals & cursors live" },
  { id: "F-72", suite: "phase3", layer: "L3", feature: "Verdi Active Loads: `sv++ studio loads` & `L` hotkey trace downstream fan-out (`svpp.loads/1`)" },
  { id: "F-73", suite: "phase3", layer: "L2", feature: "GTKWave Interchange: bidirectional `.gtkw` export/import roundtrip" },
  { id: "F-74", suite: "phase3", layer: "L2", feature: "Canonical Session: recursively sorted-key `.svpp-session` idempotent roundtrip" },
  { id: "F-75", suite: "phase3", layer: "L2", feature: "Verdi Cross-Probe: `N`/`Shift+N` edge stepping, canvas double-click driver jump & `Ctrl+W`" },
  { id: "F-76", suite: "phase3", layer: "L3", feature: "SVA/UPF Canvas2D Overlays: assertion glyphs & UPF 3.1 domain bands with 0 NaN violations" },
  { id: "F-77", suite: "phase3", layer: "L3", feature: "SimCompare Diff Overlay: Canvas2D red mismatch spans & Mismatch Strip snapping C1/C2" },
  { id: "F-78", suite: "phase3", layer: "L3", feature: "Sandboxed Protocol Decoders: zero-fork FSM/AXI4/APB/RV32I/Q8.8 bus decoding on Canvas2D" },
  { id: "F-79", suite: "phase3", layer: "L3", feature: "Simulation Rewind & Marching Mode: `sv++ studio rewind <t>` deterministic checkpoint reverse-debug" },
  { id: "F-80", suite: "phase3", layer: "L2", feature: "UVM & RAL Inspector: live Topology, Objections & RAL mirror-drift table (`svpp.uvm/1`)" },
  { id: "F-81", suite: "phase3", layer: "L2", feature: "Coverage-Hole-to-Waveform: hole-effect priority & one-click `+ Wave` witness loading" },
  { id: "F-82", suite: "phase3", layer: "L3", feature: "Verifiable AI Playbooks: closed-loop in-memory C++23 `verify_rtl_patch` PASS/FAIL receipts" },
];

// -----------------------------------------------------------------------------
// Internal DOM Query Helpers
// -----------------------------------------------------------------------------

async function findMenuTriggerSelector(cdp, label) {
  const exact = `[data-testid="menu-trigger-${label}"]`;
  const hasExact = await cdp.evalJs(`return !!document.querySelector(${JSON.stringify(exact)});`);
  if (hasExact) return exact;
  // Fallback for pre-Track-4 MenuBar (still real-clicked!)
  const fallback = await cdp.evalJs(`
    const btn = Array.from(document.querySelectorAll('header .menu-title, [role="menubar"] button'))
      .find((b) => (b.textContent || "").trim() === ${JSON.stringify(label)});
    if (!btn) return null;
    const attr = "data-e2e-menu-" + ${JSON.stringify(label.toLowerCase())};
    btn.setAttribute(attr, "1");
    return "[" + attr + '="1"]';
  `);
  if (!fallback) throw new Error(`MenuBar trigger not found for "${label}"`);
  return fallback;
}

async function findOpenMenuDropdownSelector(cdp, label) {
  const candidates = [
    `[data-testid="menu-dropdown-${label}"]`,
    '[data-testid="portal-menu"]',
    `[role="menu"][aria-label="${label}"]`,
    ".menu-pop",
  ];
  return cdp.waitForAnySelector(candidates, 4000);
}

async function clickMenuItemByText(cdp, menuSelector, substring) {
  const itemSel = await cdp.evalJs(`
    const menu = document.querySelector(${JSON.stringify(menuSelector)});
    if (!menu) return null;
    const items = Array.from(menu.querySelectorAll('[role="menuitem"], button'));
    const hit = items.find((el) => !el.disabled && (el.textContent || "").includes(${JSON.stringify(substring)}));
    if (!hit) return null;
    hit.setAttribute("data-e2e-menu-item-target", "1");
    return '[data-e2e-menu-item-target="1"]';
  `);
  if (!itemSel) {
    throw new Error(`Menu item containing "${substring}" not found in ${menuSelector}`);
  }
  await cdp.assertUnoccluded(itemSel);
  await cdp.realClick(itemSel);
  await cdp.evalJs(`
    document.querySelectorAll('[data-e2e-menu-item-target]').forEach((el) => el.removeAttribute('data-e2e-menu-item-target'));
  `);
  await sleep(100);
}

async function getWaveformMeta(cdp, baseUrl) {
  const domMeta = await cdp.evalJs(`
    const tv = document.querySelector('[data-testid="trace-view"]');
    const cv = document.querySelector('[data-testid="wave-canvas"]') || tv?.querySelector('canvas');
    const src = cv?.hasAttribute("data-t-start") ? cv : tv;
    const num = (v) => (v !== null && v !== undefined && v !== "" && Number.isFinite(Number(v)) ? Number(v) : null);
    return {
      hasDataAttrs: Boolean(src && src.hasAttribute("data-t-start")),
      tStart: num(src?.getAttribute("data-t-start")),
      tEnd: num(src?.getAttribute("data-t-end")),
      c1: num(src?.getAttribute("data-c1")),
      c2: num(src?.getAttribute("data-c2")),
      precisionStep: num(src?.getAttribute("data-precision-step")) ?? 1,
      timeUnit: src?.getAttribute("data-time-unit") || "ticks",
      timescaleStr: src?.getAttribute("data-timescale-str") || null,
      c1PillText: document.querySelector('[data-testid="cursor-c1-pill"]')?.textContent?.trim() ?? "",
      c2PillText: document.querySelector('[data-testid="cursor-c2-pill"]')?.textContent?.trim() ?? "",
      dtPillText: document.querySelector('[data-testid="cursor-dt-pill"]')?.textContent?.trim() ?? "",
    };
  `);

  // Also query /ui/state as authoritative fallback when data-* attributes are absent
  if (!domMeta.hasDataAttrs && baseUrl) {
    try {
      const resp = await fetch(`${baseUrl}/ui/state`);
      if (resp.ok) {
        const ui = await resp.json();
        const vp = ui.viewport ?? ui.ui_state?.viewport ?? {};
        domMeta.tStart = domMeta.tStart ?? vp.t_start ?? 0;
        domMeta.tEnd = domMeta.tEnd ?? vp.t_end ?? 100;
        domMeta.c1 = domMeta.c1 ?? vp.cursor_primary ?? null;
        domMeta.c2 = domMeta.c2 ?? vp.cursor_secondary ?? null;
      }
    } catch {
      // ignore
    }
  }

  if (domMeta.c1 === null) domMeta.c1 = parseCursorPillValue(domMeta.c1PillText);
  if (domMeta.c2 === null) domMeta.c2 = parseCursorPillValue(domMeta.c2PillText);
  return domMeta;
}

// -----------------------------------------------------------------------------
// Suite 1: MenuBar Portal Occlusion & Navigation (F-01 .. F-07)
// -----------------------------------------------------------------------------

export async function runMenuBarSuite(cdp) {
  const menuLabels = ["File", "Demos", "View", "Evidence", "Help"];
  const testedThemes = ["graphite-mono-light", "graphite-mono-dark"];

  for (const themeId of testedThemes) {
    await cdp.selectOption('[data-testid="theme-switcher"]', themeId);
    await sleep(100);

    for (const label of menuLabels) {
      const triggerSel = await findMenuTriggerSelector(cdp, label);
      await cdp.assertUnoccluded(triggerSel);
      await cdp.realClick(triggerSel);
      const dropSel = await findOpenMenuDropdownSelector(cdp, label);
      // 5-point elementFromPoint on menu container + top/middle/bottom items!
      await cdp.assertUnoccludedMenuItems(dropSel);

      // Verify Portal rendering (mounted under document.body with high z-index)
      const portalCheck = await cdp.evalJs(`
        const el = document.querySelector(${JSON.stringify(dropSel)});
        if (!el) return { ok: false, reason: "missing" };
        const cs = getComputedStyle(el);
        const z = parseInt(cs.zIndex || "0", 10);
        const inBodyPortal = el.parentElement === document.body || el.getAttribute("data-portal-menu") === "true" || Boolean(el.closest('[data-portal-menu="true"]'));
        return { ok: inBodyPortal && z >= 9000, inBodyPortal, zIndex: z, position: cs.position };
      `);
      assert(
        portalCheck.ok,
        `MenuBar "${label}" (${themeId}) must render in document.body Portal with z-index>=9000, got ${JSON.stringify(portalCheck)}`,
      );

      // Dismiss with real Escape key
      await cdp.realKey("Escape");
      await cdp.waitForCondition(
        `menu "${label}" closed after Escape`,
        `return !document.querySelector(${JSON.stringify(dropSel)});`,
        3000,
      );
    }
  }

  // Click real items through the unoccluded Portal menus:
  // 1) View -> Theme: Graphite Mono Light
  await cdp.realClick(await findMenuTriggerSelector(cdp, "View"));
  let dropSel = await findOpenMenuDropdownSelector(cdp, "View");
  await clickMenuItemByText(cdp, dropSel, "Graphite Mono Light");
  await cdp.waitForCondition(
    "View menu switched theme to Graphite Mono Light",
    `return document.documentElement.dataset.theme === "graphite-mono-light";`,
    4000,
  );

  // 2) Demos -> 4-bit Sync Counter -> then back to X-Origin Pipeline Bug
  await cdp.realClick(await findMenuTriggerSelector(cdp, "Demos"));
  dropSel = await findOpenMenuDropdownSelector(cdp, "Demos");
  await clickMenuItemByText(cdp, dropSel, "Sync Counter");
  await cdp.waitForCondition(
    "Demos menu loaded Sync Counter",
    `return (document.querySelector('[data-testid="tb-demo-select"]')?.value ?? "") === "counter";`,
    6000,
  );

  await cdp.realClick(await findMenuTriggerSelector(cdp, "Demos"));
  dropSel = await findOpenMenuDropdownSelector(cdp, "Demos");
  await clickMenuItemByText(cdp, dropSel, "X-Origin Pipeline Bug");
  await cdp.waitForCondition(
    "Demos menu restored X-Origin Pipe",
    `return (document.querySelector('[data-testid="tb-demo-select"]')?.value ?? "") === "x-origin";`,
    6000,
  );
  await cdp.waitForSelector('[data-testid="trace-row-x_origin_pipe.data_in"]', 6000);

  // 3) Evidence -> Inspect Full Scope @ C1
  await cdp.realClick(await findMenuTriggerSelector(cdp, "Evidence"));
  dropSel = await findOpenMenuDropdownSelector(cdp, "Evidence");
  await clickMenuItemByText(cdp, dropSel, "Inspect Full Scope");
  await sleep(150);

  // 3B) macOS Traffic-Light Safe-Area & Fullscreen Inset Transition + Zero Toolbar Layout Shift
  const macSafeArea = await cdp.evalJs(`
    const root = document.documentElement;
    const prevPlat = root.dataset.platform;
    const prevFs = root.dataset.fullscreen;
    root.dataset.platform = "macos";
    root.dataset.fullscreen = "false";
    const windowedBrand = document.querySelector(".menubar-brand")?.getBoundingClientRect();
    root.dataset.fullscreen = "true";
    const fullscreenBrand = document.querySelector(".menubar-brand")?.getBoundingClientRect();
    if (prevPlat === undefined) delete root.dataset.platform; else root.dataset.platform = prevPlat;
    if (prevFs === undefined) delete root.dataset.fullscreen; else root.dataset.fullscreen = prevFs;
    return {
      windowedLeft: windowedBrand ? Math.round(windowedBrand.left) : -1,
      fullscreenLeft: fullscreenBrand ? Math.round(fullscreenBrand.left) : -1,
    };
  `);
  assert(
    macSafeArea.windowedLeft >= 78,
    `macOS windowed traffic-light safe area violated: .menubar-brand left=${macSafeArea.windowedLeft}px (expected >= 78px)`,
  );
  assert(
    macSafeArea.fullscreenLeft >= 0 && macSafeArea.fullscreenLeft <= 20,
    `macOS fullscreen failed to reclaim traffic-light gutter: .menubar-brand left=${macSafeArea.fullscreenLeft}px (expected <= 20px)`,
  );

  // Clicking +, -, Fit in native macOS windowed mode must NOT trigger native startDragging
  // AND must NOT shift any toolbar button position.
  await cdp.evalJs(`
    window.__e2eDragCalls = [];
    window.__e2ePrevWebkit = window.webkit;
    window.__e2ePrevPlat = document.documentElement.dataset.platform;
    window.__e2ePrevFs = document.documentElement.dataset.fullscreen;
    document.documentElement.dataset.platform = "macos";
    document.documentElement.dataset.fullscreen = "false";
    window.webkit = {
      messageHandlers: {
        svppWindow: { postMessage: (msg) => window.__e2eDragCalls.push(msg) },
      },
    };
  `);
  const beforeBtns = await cdp.evalJs(`
    return ["tb-zoom-in", "tb-zoom-out", "tb-zoom-fit"].map((id) => {
      const r = document.querySelector('[data-testid="' + id + '"]')?.getBoundingClientRect();
      return { id, left: r?.left ?? 0, top: r?.top ?? 0 };
    });
  `);
  await cdp.realClick('[data-testid="tb-zoom-in"]', { verifyUnoccluded: true });
  await sleep(100);
  await cdp.realClick('[data-testid="tb-zoom-out"]', { verifyUnoccluded: true });
  await sleep(100);
  await cdp.realClick('[data-testid="tb-zoom-fit"]', { verifyUnoccluded: true });
  await sleep(100);
  const afterBtns = await cdp.evalJs(`
    const dragCalls = window.__e2eDragCalls ?? [];
    const btns = ["tb-zoom-in", "tb-zoom-out", "tb-zoom-fit"].map((id) => {
      const r = document.querySelector('[data-testid="' + id + '"]')?.getBoundingClientRect();
      return { id, left: r?.left ?? 0, top: r?.top ?? 0 };
    });
    if (window.__e2ePrevWebkit === undefined) delete window.webkit;
    else window.webkit = window.__e2ePrevWebkit;
    if (window.__e2ePrevPlat === undefined) delete document.documentElement.dataset.platform;
    else document.documentElement.dataset.platform = window.__e2ePrevPlat;
    if (window.__e2ePrevFs === undefined) delete document.documentElement.dataset.fullscreen;
    else document.documentElement.dataset.fullscreen = window.__e2ePrevFs;
    delete window.__e2eDragCalls;
    delete window.__e2ePrevWebkit;
    delete window.__e2ePrevPlat;
    delete window.__e2ePrevFs;
    return { dragCalls, btns };
  `);
  assert(
    afterBtns.dragCalls.length === 0,
    `Clicking +/-/Fit toolbar buttons leaked native window drag: ${JSON.stringify(afterBtns.dragCalls)}`,
  );
  for (let i = 0; i < beforeBtns.length; ++i) {
    const dx = Math.abs(afterBtns.btns[i].left - beforeBtns[i].left);
    const dy = Math.abs(afterBtns.btns[i].top - beforeBtns[i].top);
    assert(
      dx <= 1.5 && dy <= 1.5,
      `Toolbar button ${beforeBtns[i].id} shifted during zoom clicks: Δx=${dx.toFixed(1)}px, Δy=${dy.toFixed(1)}px`,
    );
  }

  // 4) Help -> Keyboard & Workflow Guide -> verify unoccluded -> Escape close
  await cdp.realClick(await findMenuTriggerSelector(cdp, "Help"));
  dropSel = await findOpenMenuDropdownSelector(cdp, "Help");
  await clickMenuItemByText(cdp, dropSel, "Keyboard");
  const modalSel = await cdp.waitForAnySelector(['[role="dialog"]', ".shortcut-modal"], 4000);
  await cdp.assertUnoccluded(modalSel);
  await cdp.realKey("Escape");
  await sleep(100);

  // 5) File -> Refresh Workspace
  await cdp.realClick(await findMenuTriggerSelector(cdp, "File"));
  dropSel = await findOpenMenuDropdownSelector(cdp, "File");
  await clickMenuItemByText(cdp, dropSel, "Refresh Workspace");
  await sleep(120);

  return { menusVerified: menuLabels.length * testedThemes.length, actionsVerified: 5 };
}

// -----------------------------------------------------------------------------
// Suite 2: VCS/Xcelium Explorer & Strict Legacy Inline-Button Ban (F-08 .. F-15)
// -----------------------------------------------------------------------------

export async function runExplorerSuite(cdp) {
  // 1. Verify VCS/Xcelium split Explorer structure
  await cdp.waitForSelector('[data-testid="design-tree"]', 8000);
  await cdp.waitForSelector('[data-testid="design-hierarchy-tree"]', 5000);
  await cdp.waitForSelector('[data-testid="design-signals-table"]', 5000);

  // 2. Verify collapsible hierarchy tree scope node & click selection
  const firstScopeSel = await cdp.evalJs(`
    const sc = document.querySelector('[data-testid="design-hierarchy-tree"] [data-testid^="tree-scope-"]');
    return sc ? '[data-testid="' + sc.getAttribute("data-testid") + '"]' : null;
  `);
  assert(firstScopeSel, "No scope node found inside [data-testid=\"design-hierarchy-tree\"]");
  await cdp.realClick(firstScopeSel);
  await sleep(80);

  // 3. Verify signals table populated & filter search works
  const sigCountBefore = await cdp.evalJs(
    `return document.querySelectorAll('[data-testid="design-signals-table"] [data-testid^="tree-sig-"]').length;`,
  );
  assert(sigCountBefore > 0, "Expected signals in [data-testid=\"design-signals-table\"]");

  const filterSel = await cdp.waitForAnySelector(
    ['[data-testid="explorer-signal-filter"]', '[data-testid="design-tree"] input[type="search"]'],
    3000,
  );
  await cdp.realType("data_in", { selector: filterSel, clearFirst: true });
  await sleep(120);
  const sigCountFiltered = await cdp.evalJs(
    `return document.querySelectorAll('[data-testid="design-signals-table"] [data-testid^="tree-sig-"]').length;`,
  );
  assert(
    sigCountFiltered >= 1 && sigCountFiltered <= sigCountBefore,
    `Explorer filter failed: before=${sigCountBefore}, filtered=${sigCountFiltered}`,
  );
  // Clear filter
  await cdp.realClick(filterSel);
  await cdp.evalJs(`
    const el = document.querySelector(${JSON.stringify(filterSel)});
    const setter = Object.getOwnPropertyDescriptor(HTMLInputElement.prototype, "value").set;
    setter.call(el, "");
    el.dispatchEvent(new Event("input", { bubbles: true }));
    el.dispatchEvent(new Event("change", { bubbles: true }));
  `);
  await sleep(100);

  // 4. STRICT BAN: ZERO legacy inline buttons (Cone / W? / X? / +) on Explorer rows
  const explorerInlineOffenders = await cdp.evalJs(`
    const rows = Array.from(document.querySelectorAll('[data-testid="design-tree"] [data-testid^="tree-sig-"]'));
    const bad = [];
    for (const row of rows) {
      const btns = Array.from(row.querySelectorAll("button"));
      for (const b of btns) {
        bad.push({
          row: row.getAttribute("data-testid"),
          text: (b.textContent || "").trim(),
          title: b.getAttribute("title") || "",
          className: String(b.className || ""),
        });
      }
    }
    return bad;
  `);
  assert(
    explorerInlineOffenders.length === 0,
    `LEGACY INLINE BUTTONS FOUND in Design Explorer signal rows (must be ZERO; use Portal right-click context menu): ${JSON.stringify(explorerInlineOffenders.slice(0, 8))}`,
  );

  // 5. STRICT BAN: ZERO legacy inline buttons (C / X / ↑ / ↓ / ×) on Waveform rows
  const waveInlineOffenders = await cdp.evalJs(`
    const rows = Array.from(document.querySelectorAll('[data-testid="trace-view"] [data-testid^="trace-row-"]'));
    const bad = [];
    for (const row of rows) {
      const btns = Array.from(row.querySelectorAll("button"));
      for (const b of btns) {
        const tid = b.getAttribute("data-testid") || "";
        // Multi-bit bus expand chevron is the ONLY allowed inline button on a trace row
        if (tid.startsWith("expand-bus-")) continue;
        bad.push({
          row: row.getAttribute("data-testid"),
          testid: tid,
          text: (b.textContent || "").trim(),
          title: b.getAttribute("title") || "",
          className: String(b.className || ""),
        });
      }
    }
    const legacyGroups = document.querySelectorAll('[data-testid="trace-view"] .trace-row-btns').length;
    return { bad, legacyGroups };
  `);
  assert(
    waveInlineOffenders.bad.length === 0 && waveInlineOffenders.legacyGroups === 0,
    `LEGACY INLINE BUTTONS FOUND in Waveform trace rows (must be ZERO; use Portal right-click context menu): ${JSON.stringify(waveInlineOffenders)}`,
  );

  // 6. Explorer Portal Right-Click Context Menu: unoccluded + real clicks
  const targetSigSel = '[data-testid="tree-sig-x_origin_pipe.data_in"]';
  await cdp.waitForSelector(targetSigSel, 4000);
  await cdp.realRightClick(targetSigSel);
  const ctxSel = '[data-testid="explorer-signal-context-menu"]';
  await cdp.waitForSelector(ctxSel, 4000);
  await cdp.assertUnoccludedMenuItems(ctxSel);

  // Verify core context menu actions are present
  const expectedCtxIds = [
    "ctx-explorer-add-wave",
    "ctx-explorer-cone",
    "ctx-explorer-xorigin",
    "ctx-explorer-why",
    "ctx-explorer-force",
    "ctx-explorer-source",
    "ctx-explorer-copy",
  ];
  const missingCtx = await cdp.evalJs(`
    const menu = document.querySelector(${JSON.stringify(ctxSel)});
    return ${JSON.stringify(expectedCtxIds)}.filter((id) => !menu.querySelector('[data-testid="' + id + '"]'));
  `);
  assert(
    missingCtx.length === 0,
    `Explorer context menu missing required items: ${missingCtx.join(", ")}`,
  );

  // Real-click "Trace Driver Cone"
  await cdp.realClick('[data-testid="ctx-explorer-cone"]', { verifyUnoccluded: true });
  await sleep(160);

  // Re-open and real-click "Find X-Origin"
  await cdp.realRightClick(targetSigSel);
  await cdp.waitForSelector(ctxSel, 4000);
  await cdp.assertUnoccludedMenuItems(ctxSel);
  await cdp.realClick('[data-testid="ctx-explorer-xorigin"]', { verifyUnoccluded: true });
  await sleep(160);

  // Re-open and real-click "Add to Waveform"
  await cdp.realRightClick(targetSigSel);
  await cdp.waitForSelector(ctxSel, 4000);
  await cdp.realClick('[data-testid="ctx-explorer-add-wave"]', { verifyUnoccluded: true });
  await sleep(120);

  return {
    signalsInTable: sigCountBefore,
    explorerInlineOffenders: 0,
    waveInlineOffenders: 0,
    explorerContextItemsVerified: expectedCtxIds.length,
  };
}

// -----------------------------------------------------------------------------
// Suite 3: Dockview Pane Rearrange & DnD Hygiene (F-16 .. F-20)
// -----------------------------------------------------------------------------

export async function runDndSuite(cdp) {
  await assertNoOrphanedDropzones(cdp, "before DnD suite");

  // 3A. Real Dockview tab drag-rearrange
  const dockDragPair = await cdp.evalJs(`
    const tabs = Array.from(document.querySelectorAll(".dv-tab")).filter((t) => {
      const r = t.getBoundingClientRect();
      return r.width > 20 && r.height > 10;
    });
    const groups = Array.from(document.querySelectorAll(".dv-groupview")).filter((g) => {
      const r = g.getBoundingClientRect();
      return r.width > 120 && r.height > 120;
    });
    if (tabs.length < 2 || groups.length < 2) return null;
    // Prefer dragging svSource or svConsole tab onto another group
    const srcTab = tabs.find((t) => /svSource|svConsole|svCone|RTL Source|Evidence|Causal/i.test(t.textContent || "")) || tabs[tabs.length - 1];
    const srcGroup = srcTab.closest(".dv-groupview");
    const dstGroup = groups.find((g) => g !== srcGroup) || groups[0];
    const sr = srcTab.getBoundingClientRect();
    const dr = dstGroup.getBoundingClientRect();
    return {
      tabLabel: (srcTab.textContent || "").trim(),
      from: { x: sr.left + sr.width / 2, y: sr.top + sr.height / 2 },
      to: { x: dr.left + dr.width * 0.5, y: dr.top + dr.height * 0.5 },
    };
  `);
  assert(dockDragPair, "Unable to locate Dockview tab + target group for rearrange test");

  await cdp.realDrag(dockDragPair.from, dockDragPair.to, { steps: 14, stepDelayMs: 20, settleMs: 180 });
  await assertNoOrphanedDropzones(cdp, `after Dockview tab rearrange (${dockDragPair.tabLabel})`);

  // 3B. Real Dockview tab drag cancelled mid-flight with Escape
  const tabForCancel = await cdp.evalJs(`
    const t = Array.from(document.querySelectorAll(".dv-tab")).find((el) => {
      const r = el.getBoundingClientRect();
      return r.width > 20 && r.height > 10;
    });
    if (!t) return null;
    const r = t.getBoundingClientRect();
    return { x: r.left + r.width / 2, y: r.top + r.height / 2 };
  `);
  assert(tabForCancel, "No Dockview tab found for Escape-cancel DnD test");
  await cdp.realDrag(
    tabForCancel,
    { x: cdp.viewport.width * 0.5, y: cdp.viewport.height * 0.5 },
    { steps: 10, stepDelayMs: 18, cancelWithEscape: true, settleMs: 160 },
  );
  await assertNoOrphanedDropzones(cdp, "after Dockview tab drag Escape cancel");

  // Toggle Wave+Source -> Debug layout preset via View menu so Dockview cleanly resets to canonical Debug layout
  await cdp.realClick(await findMenuTriggerSelector(cdp, "View"));
  let viewMenu = await findOpenMenuDropdownSelector(cdp, "View");
  await clickMenuItemByText(cdp, viewMenu, "Wave + Source");
  await sleep(160);
  await cdp.realClick(await findMenuTriggerSelector(cdp, "View"));
  viewMenu = await findOpenMenuDropdownSelector(cdp, "View");
  await clickMenuItemByText(cdp, viewMenu, "Layout: Debug");
  await sleep(180);
  await assertNoOrphanedDropzones(cdp, "after restoring Debug layout");

  // 3C. Explorer -> Waveform drag-and-drop (remove signal via context menu, then drag back)
  const sigPath = "x_origin_pipe.data_in";
  const traceRowSel = `[data-testid="trace-row-${sigPath}"]`;
  const treeSigSel = `[data-testid="tree-sig-${sigPath}"]`;
  await cdp.waitForSelector(traceRowSel, 6000);
  await cdp.realRightClick(traceRowSel);
  await cdp.waitForSelector('[data-testid="ctx-action-remove"]', 4000);
  await cdp.realClick('[data-testid="ctx-action-remove"]', { verifyUnoccluded: true });
  await cdp.waitForCondition(
    "trace removed before Explorer->Wave DnD",
    `return !document.querySelector(${JSON.stringify(traceRowSel)});`,
    4000,
  );

  // Attempt native real pointer drag first
  await cdp.waitForSelector(treeSigSel, 4000);
  await cdp.realDrag(treeSigSel, '[data-testid="trace-view"]', { steps: 12, stepDelayMs: 18, settleMs: 160 });
  await assertNoOrphanedDropzones(cdp, "after Explorer->Wave real pointer drag");

  let restoredViaNativeDnd = await cdp.evalJs(`return !!document.querySelector(${JSON.stringify(traceRowSel)});`);
  if (!restoredViaNativeDnd) {
    // Headless Chromium CDP mouse events may not trigger HTML5 draggable DataTransfer
    // across frames; exercise explicit HTML5 DragEvent using Track 4 MIME contract.
    await cdp.evalJs(`
      const src = document.querySelector(${JSON.stringify(treeSigSel)});
      const dst = document.querySelector('[data-testid="trace-view"]');
      const dt = new DataTransfer();
      dt.setData("application/x-svpp-signal", ${JSON.stringify(sigPath)});
      dt.setData("application/x-svpp-signals", JSON.stringify([${JSON.stringify(sigPath)}]));
      src.dispatchEvent(new DragEvent("dragstart", { bubbles: true, cancelable: true, dataTransfer: dt }));
      dst.dispatchEvent(new DragEvent("dragenter", { bubbles: true, cancelable: true, dataTransfer: dt }));
      dst.dispatchEvent(new DragEvent("dragover", { bubbles: true, cancelable: true, dataTransfer: dt }));
      dst.dispatchEvent(new DragEvent("drop", { bubbles: true, cancelable: true, dataTransfer: dt }));
      src.dispatchEvent(new DragEvent("dragend", { bubbles: true, cancelable: true, dataTransfer: dt }));
    `);
    await cdp.waitForSelector(traceRowSel, 5000);
  }
  await assertNoOrphanedDropzones(cdp, "after Explorer->Wave drop");

  // Explorer drag cancelled with Escape
  await cdp.realDrag(treeSigSel, '[data-testid="trace-view"]', {
    steps: 8,
    stepDelayMs: 15,
    cancelWithEscape: true,
    settleMs: 140,
  });
  await assertNoOrphanedDropzones(cdp, "after Explorer->Wave Escape cancel");

  // 3D. Waveform trace reorder drag
  const twoTraceRows = await cdp.evalJs(`
    const rows = Array.from(document.querySelectorAll('[data-testid="trace-view"] [data-testid^="trace-row-"]'));
    if (rows.length < 2) return null;
    return [
      '[data-testid="' + rows[0].getAttribute("data-testid") + '"]',
      '[data-testid="' + rows[1].getAttribute("data-testid") + '"]',
    ];
  `);
  if (twoTraceRows) {
    await cdp.realDrag(twoTraceRows[0], twoTraceRows[1], { steps: 10, stepDelayMs: 16, settleMs: 140 });
    await assertNoOrphanedDropzones(cdp, "after Waveform trace reorder drag");
  }

  return { dockRearranged: true, explorerDropRestored: true, nativePointerDnd: restoredViaNativeDnd };
}

// -----------------------------------------------------------------------------
// Suite 4: VCS/Verdi Waveform & Canvas Geometry/Pixel Suite (F-21 .. F-35)
// -----------------------------------------------------------------------------

export async function runWaveformCanvasSuite(cdp, baseUrl) {
  // Ensure waveform has full simulation span
  await cdp.waitForSelector('[data-testid="trace-view"]', 8000);
  const fitBtn = await cdp.evalJs(
    `return document.querySelector('[data-testid="wave-zoom-fit"]') ? '[data-testid="wave-zoom-fit"]' : '[data-testid="tb-zoom-fit"]';`,
  );
  await cdp.realClick(fitBtn);
  await sleep(140);

  const canvasSel = await cdp.waitForAnySelector(
    ['[data-testid="wave-canvas"]', '[data-testid="trace-view"] canvas'],
    5000,
  );
  const box = await cdp.getBox(canvasSel);
  assert(box.width >= 200 && box.height >= 80, `Waveform canvas unexpectedly small: ${box.width}x${box.height}`);

  // 4A. Layer 3 Non-blank Canvas Bitmap & Color Diversity Verification
  const canvasStats = await cdp.evalJs(`
    const c = document.querySelector(${JSON.stringify(canvasSel)});
    const ctx = c.getContext("2d");
    const w = c.width;
    const h = c.height;
    let distinct = 0;
    try {
      const img = ctx.getImageData(0, 0, w, h).data;
      const buckets = new Set();
      const step = Math.max(1, Math.floor((w * h) / 25000));
      for (let i = 0; i < w * h; i += step) {
        const off = i * 4;
        if (img[off + 3] === 0) continue;
        buckets.add(((img[off] >> 4) << 8) | ((img[off + 1] >> 4) << 4) | (img[off + 2] >> 4));
      }
      distinct = buckets.size;
    } catch {
      distinct = -1;
    }
    return { bitmapWidth: w, bitmapHeight: h, distinctColors: distinct };
  `);
  assert(
    canvasStats.bitmapWidth > 0 && canvasStats.bitmapHeight > 0,
    `Waveform canvas has zero bitmap dimensions: ${JSON.stringify(canvasStats)}`,
  );
  if (canvasStats.distinctColors >= 0) {
    assert(
      canvasStats.distinctColors >= 4,
      `Waveform canvas appears blank/monochrome (distinctColors=${canvasStats.distinctColors})`,
    );
  } else {
    // Fallback: verify clipped screenshot color diversity
    const shot = await cdp.captureScreenshotPng();
    const div = analyzePngColorDiversity(shot);
    assert(div.distinctColorBuckets >= 6, `Rendered studio screenshot lacks color diversity (${div.distinctColorBuckets})`);
  }

  // 4B. Layer 3 Strict SV Timescale Precision Quantization Probes (C1 & Shift+Click C2)
  const plotY = box.top + Math.min(box.height * 0.55, Math.max(44, box.height - 20));
  const fractions = [0.237, 0.413, 0.689];
  const sampledC1 = [];
  for (const frac of fractions) {
    const clickX = box.left + box.width * frac;
    await cdp.realClick({ x: clickX, y: plotY }, { settleMs: 110 });
    const meta = await getWaveformMeta(cdp, baseUrl);
    assert(meta.c1 !== null, `Single click at x=${Math.round(clickX)} did not set C1 (${JSON.stringify(meta)})`);
    assert(
      isQuantizedToTimescale(meta.c1, meta.precisionStep),
      `FRACTIONAL SUB-PRECISION C1 DETECTED: C1=${meta.c1} is NOT an integer multiple of precisionStep=${meta.precisionStep}`,
    );
    sampledC1.push(meta.c1);
  }
  assert(
    new Set(sampledC1).size >= 2,
    `Clicking 3 distinct canvas X positions did not move C1: ${JSON.stringify(sampledC1)}`,
  );

  // Shift+Click sets C2 with Δt, strictly quantized
  await cdp.realClick({ x: box.left + box.width * 0.784, y: plotY }, { shift: true, settleMs: 120 });
  const c2Meta = await getWaveformMeta(cdp, baseUrl);
  assert(c2Meta.c2 !== null, `Shift+Click on canvas did not set C2 (${JSON.stringify(c2Meta)})`);
  assert(
    isQuantizedToTimescale(c2Meta.c2, c2Meta.precisionStep),
    `FRACTIONAL SUB-PRECISION C2 DETECTED: C2=${c2Meta.c2} vs precisionStep=${c2Meta.precisionStep}`,
  );
  assert(
    c2Meta.dtPillText.length > 0 || (c2Meta.c1 !== null && c2Meta.c2 !== null),
    `Expected Δt cursor readout after setting C1 & C2`,
  );

  // 4C. Layer 2 + Layer 3 VCS/Verdi Left-to-Right Drag-Zoom, Rubber-Band & Zoom Stack
  const beforeZoom = await getWaveformMeta(cdp, baseUrl);
  const spanBefore = (beforeZoom.tEnd ?? 100) - (beforeZoom.tStart ?? 0);
  assert(spanBefore > 0, `Invalid initial waveform time span: ${JSON.stringify(beforeZoom)}`);

  let rubberBandSeen = null;
  await cdp.realDrag(
    { x: box.left + box.width * 0.22, y: plotY },
    { x: box.left + box.width * 0.62, y: plotY },
    {
      steps: 14,
      stepDelayMs: 20,
      settleMs: 160,
      onMidDrag: async () => {
        rubberBandSeen = await cdp.evalJs(`
          const rb = document.querySelector('[data-testid="wave-zoom-box"], [data-testid="wave-rubberband"], .wave-rubberband');
          if (!rb) return { visible: false };
          const r = rb.getBoundingClientRect();
          return {
            visible: r.width > 6 && r.height > 10,
            width: Math.round(r.width),
            height: Math.round(r.height),
            direction: rb.getAttribute("data-direction") || null,
          };
        `);
      },
    },
  );
  assert(
    rubberBandSeen?.visible,
    `Expected rubber-band drag-zoom overlay during left-to-right canvas drag, got ${JSON.stringify(rubberBandSeen)}`,
  );

  const afterZoom = await getWaveformMeta(cdp, baseUrl);
  const spanAfter = (afterZoom.tEnd ?? 100) - (afterZoom.tStart ?? 0);
  assert(
    spanAfter < spanBefore * 0.85,
    `Left-to-right drag did not narrow waveform time window: before=[${beforeZoom.tStart},${beforeZoom.tEnd}] (${spanBefore}), after=[${afterZoom.tStart},${afterZoom.tEnd}] (${spanAfter})`,
  );
  assert(
    isQuantizedToTimescale(afterZoom.tStart, afterZoom.precisionStep) &&
      isQuantizedToTimescale(afterZoom.tEnd, afterZoom.precisionStep),
    `Zoomed viewport bounds [${afterZoom.tStart}, ${afterZoom.tEnd}] not quantized to precisionStep=${afterZoom.precisionStep}`,
  );

  // Zoom Back (`[` or `wave-zoom-back`) restores previous window
  const hasZoomBackBtn = await cdp.evalJs(`return !!document.querySelector('[data-testid="wave-zoom-back"]');`);
  if (hasZoomBackBtn) {
    await cdp.realClick('[data-testid="wave-zoom-back"]');
  } else {
    await cdp.realKey("[");
  }
  await sleep(140);
  const afterBack = await getWaveformMeta(cdp, baseUrl);
  const spanAfterBack = (afterBack.tEnd ?? 100) - (afterBack.tStart ?? 0);
  assert(
    spanAfterBack > spanAfter,
    `Zoom Back did not restore wider window: zoomed=${spanAfter}, afterBack=${spanAfterBack}`,
  );

  // Zoom in again, then test VCS/Verdi Right-to-Left drag -> Zoom Full!
  await cdp.realDrag(
    { x: box.left + box.width * 0.3, y: plotY },
    { x: box.left + box.width * 0.65, y: plotY },
    { steps: 10, stepDelayMs: 16, settleMs: 140 },
  );
  const zoomedAgain = await getWaveformMeta(cdp, baseUrl);
  const spanZoomedAgain = (zoomedAgain.tEnd ?? 100) - (zoomedAgain.tStart ?? 0);

  await cdp.realDrag(
    { x: box.left + box.width * 0.72, y: plotY },
    { x: box.left + box.width * 0.22, y: plotY },
    { steps: 12, stepDelayMs: 16, settleMs: 160 },
  );
  const afterRtl = await getWaveformMeta(cdp, baseUrl);
  const spanAfterRtl = (afterRtl.tEnd ?? 100) - (afterRtl.tStart ?? 0);
  assert(
    spanAfterRtl >= spanBefore * 0.9 && spanAfterRtl > spanZoomedAgain,
    `Right-to-left VCS/Verdi drag did not zoom full: zoomed=${spanZoomedAgain}, afterRtl=${spanAfterRtl}, full=${spanBefore}`,
  );

  // Wheel zoom anchored at cursor + `F` fit full
  await cdp.realWheel({ x: box.left + box.width * 0.5, y: plotY }, { deltaY: -180, settleMs: 120 });
  await cdp.realKey("f");
  await sleep(120);

  // 4C-bis. Real C++ Host Zoom Region Retention + Horizontal Timeline Scrollbar
  // Focus [20, 44] with C1=0 and verify BOTH tStart AND tEnd survive live C++ host roundtrip
  // (never clamped back to [0, end_time]), clicking '+' stays inside [20, 44] (anti-0ns-snap),
  // and the horizontal scrollbar pans right while preserving span.
  await fetch(`${baseUrl}/ui/command`, {
    method: "POST",
    headers: { "Content-Type": "application/json" },
    body: JSON.stringify({
      action: "focus_time",
      t_start: 20,
      t_end: 44,
      cursor_primary: 0,
      cursor_secondary: null,
    }),
  });
  await cdp.waitForCondition(
    "svWave focused to [20, 44]",
    `const cv = document.querySelector('[data-testid="wave-canvas"]');
     return cv?.getAttribute('data-t-start') === '20' && cv?.getAttribute('data-t-end') === '44';`,
    5000,
  );
  await cdp.realClick('[data-testid="tb-zoom-in"]', { verifyUnoccluded: true });
  await sleep(180);
  const afterBtnZoom = await getWaveformMeta(cdp, baseUrl);
  assert(
    afterBtnZoom.tStart >= 20 && afterBtnZoom.tEnd <= 44 && afterBtnZoom.tEnd - afterBtnZoom.tStart < 24,
    `Toolbar '+' failed to stay inside zoomed region [20, 44]: got [${afterBtnZoom.tStart}, ${afterBtnZoom.tEnd}]`,
  );

  // Horizontal scrollbar thumb must be strictly narrower than its track when zoomed in,
  // and clicking right arrow must pan tStart forward while preserving span.
  const hscrollGeom = await cdp.evalJs(`
    const track = document.querySelector('[data-testid="wave-hscroll-track"]')?.getBoundingClientRect();
    const thumb = document.querySelector('[data-testid="wave-hscroll-thumb"]')?.getBoundingClientRect();
    return { trackW: track?.width ?? 0, thumbW: thumb?.width ?? 0 };
  `);
  assert(
    hscrollGeom.trackW > 40 && hscrollGeom.thumbW > 0 && hscrollGeom.thumbW < hscrollGeom.trackW - 4,
    `Expected visible proportional horizontal scrollbar thumb when zoomed in, got ${JSON.stringify(hscrollGeom)}`,
  );
  const beforePanSpan = afterBtnZoom.tEnd - afterBtnZoom.tStart;
  await cdp.realClick('[data-testid="wave-hscroll-right"]', { verifyUnoccluded: true });
  await sleep(160);
  const afterPan = await getWaveformMeta(cdp, baseUrl);
  assert(
    afterPan.tStart > afterBtnZoom.tStart && Math.abs((afterPan.tEnd - afterPan.tStart) - beforePanSpan) <= 2,
    `Horizontal scrollbar pan-right failed: before=[${afterBtnZoom.tStart},${afterBtnZoom.tEnd}], after=[${afterPan.tStart},${afterPan.tEnd}]`,
  );
  await cdp.realClick('[data-testid="tb-zoom-fit"]', { verifyUnoccluded: true });
  await sleep(140);

  // 4C-ter. Live WaveDrom Diagram Control Plane (apply_wave_diagram RPC -> SSE -> svWave Canvas)
  await fetch(`${baseUrl}/api/rpc`, {
    method: "POST",
    headers: { "Content-Type": "application/json" },
    body: JSON.stringify({
      method: "apply_wave_diagram",
      args: {
        op: "merge",
        refClock: { signal: "x_origin_pipe.clk", edge: "posedge", showEdgeArrows: true, showCycleRuler: true },
        relations: [
          {
            id: "e2e-rel-1",
            fromSignal: "x_origin_pipe.rst_n",
            fromTime: 12,
            toSignal: "x_origin_pipe.stage1_q",
            toTime: 25,
            style: "spline",
            label: "reset ~> pipe",
            color: "rose",
          },
        ],
        timeFolds: [{ id: "e2e-fold-1", tStart: 30, tEnd: 42, label: "idle" }],
      },
    }),
  });
  await cdp.waitForCondition(
    "WaveDrom diagram patch reflected live in svWave",
    `const tv = document.querySelector('[data-testid="trace-view"]');
     return Number(tv?.getAttribute('data-relation-count') || 0) >= 1
       && Number(tv?.getAttribute('data-fold-count') || 0) === 1
       && tv?.getAttribute('data-ref-clock') === 'x_origin_pipe.clk';`,
    5000,
  );
  // Clear diagram overlays so subsequent marker/visual tests start cleanly
  await fetch(`${baseUrl}/api/rpc`, {
    method: "POST",
    headers: { "Content-Type": "application/json" },
    body: JSON.stringify({ method: "apply_wave_diagram", args: { op: "clear" } }),
  });
  await sleep(140);

  // 4C-quater. Vertical Scrollbar & Below-Viewport Waveform Rendering (Regression for blank scrolled lanes)
  const busExpandBtns = [
    '[data-testid="expand-bus-x_origin_pipe.data_in"]',
    '[data-testid="expand-bus-x_origin_pipe.stage1_q"]',
    '[data-testid="expand-bus-x_origin_pipe.stage2_q"]',
    '[data-testid="expand-bus-x_origin_pipe.data_out"]',
  ];
  for (const sel of busExpandBtns) {
    const exists = await cdp.evalJs(`
      const el = document.querySelector(${JSON.stringify(sel)});
      if (el) el.scrollIntoView({ block: 'center' });
      return !!el;
    `);
    if (exists) {
      await sleep(40);
      await cdp.realClick(sel, { verifyUnoccluded: true });
      await sleep(60);
    }
  }
  await sleep(140);
  const vscrollBefore = await cdp.evalJs(`
    const vcol = document.querySelector('[data-testid="wave-vscroll"]')?.getBoundingClientRect();
    const thumb = document.querySelector('[data-testid="wave-vscroll-thumb"]')?.getBoundingClientRect();
    const grid = document.querySelector('[data-testid="trace-grid"]');
    const host = document.querySelector('.trace-canvas-host');
    const cv = document.querySelector('[data-testid="wave-canvas"]');
    return {
      vcolW: vcol?.width ?? 0,
      vcolH: vcol?.height ?? 0,
      thumbTop: thumb?.top ?? 0,
      scrollH: grid?.scrollHeight ?? 0,
      clientH: grid?.clientHeight ?? 0,
      hostH: host?.clientHeight ?? 0,
      totalH: Number(cv?.getAttribute('data-total-h') || 0),
    };
  `);
  assert(
    vscrollBefore.vcolW >= 10 && vscrollBefore.vcolH > 80,
    `Expected visible dedicated vertical scrollbar, got ${JSON.stringify(vscrollBefore)}`,
  );
  assert(
    vscrollBefore.scrollH > vscrollBefore.clientH + 100 && vscrollBefore.hostH >= vscrollBefore.totalH - 4,
    `Expected canvas host to match full scrollable content height (no flexbox stretch clip): ${JSON.stringify(vscrollBefore)}`,
  );
  // Click vertical scrollbar down button and scroll to bottom, then sample REAL pixels on bottom half of canvas
  await cdp.realClick('[data-testid="wave-vscroll-down"]', { verifyUnoccluded: true });
  await sleep(120);
  const vscrollAfter = await cdp.evalJs(`
    const grid = document.querySelector('[data-testid="trace-grid"]');
    if (grid) {
      grid.scrollTop = grid.scrollHeight;
      grid.dispatchEvent(new Event('scroll'));
    }
    return { scrollTop: grid?.scrollTop ?? 0 };
  `);
  await sleep(180);
  const scrolledPixelCheck = await cdp.evalJs(`
    const cv = document.querySelector('[data-testid="wave-canvas"]');
    const thumb = document.querySelector('[data-testid="wave-vscroll-thumb"]')?.getBoundingClientRect();
    const ctx = cv?.getContext('2d');
    if (!cv || !ctx) return { ok: false };
    const yStart = Math.floor(cv.height * 0.55);
    const h = Math.max(10, Math.floor(cv.height * 0.4));
    const img = ctx.getImageData(0, yStart, cv.width, h).data;
    const colors = new Set();
    for (let i = 0; i < img.length; i += 16) {
      colors.add((img[i] << 16) | (img[i + 1] << 8) | img[i + 2]);
      if (colors.size >= 16) break;
    }
    return {
      ok: true,
      scrollTopAttr: Number(cv.getAttribute('data-scroll-top') || 0),
      thumbTop: thumb?.top ?? 0,
      bottomDistinctColors: colors.size,
    };
  `);
  assert(
    vscrollAfter.scrollTop > 100 &&
      scrolledPixelCheck.scrollTopAttr > 100 &&
      scrolledPixelCheck.thumbTop > vscrollBefore.thumbTop + 10 &&
      scrolledPixelCheck.bottomDistinctColors >= 3,
    `Scrolled bottom waveform lanes were blank or vertical scrollbar did not track scroll: ${JSON.stringify({ vscrollBefore, vscrollAfter, scrolledPixelCheck })}`,
  );
  // Collapse the 4 expanded buses and scroll back to top so subsequent suites stay clean
  for (const sel of busExpandBtns) {
    const exists = await cdp.evalJs(`
      const el = document.querySelector(${JSON.stringify(sel)});
      if (el) el.scrollIntoView({ block: 'center' });
      return !!el;
    `);
    if (exists) {
      await sleep(40);
      await cdp.realClick(sel, { verifyUnoccluded: true });
      await sleep(50);
    }
  }
  await cdp.evalJs(`
    const grid = document.querySelector('[data-testid="trace-grid"]');
    if (grid) { grid.scrollTop = 0; grid.dispatchEvent(new Event('scroll')); }
  `);
  await sleep(120);

  // 4D. Named Markers CRUD + Jump + .svppw Roundtrip
  await cdp.realClick({ x: box.left + box.width * 0.3, y: plotY }, { settleMs: 100 });
  const markerTargetMeta = await getWaveformMeta(cdp, baseUrl);
  const addMarkerSel = '[data-testid="wave-add-marker"]';
  const hasAddMarker = await cdp.evalJs(`return !!document.querySelector(${JSON.stringify(addMarkerSel)});`);
  if (hasAddMarker) {
    await cdp.realClick(addMarkerSel, { verifyUnoccluded: true });
  } else {
    await cdp.realKey("m");
  }
  await sleep(140);

  const markerFlagSel = await cdp.waitForAnySelector(
    ['[data-testid="wave-marker-flag"]', '[data-testid^="wave-marker-flag-"]'],
    4000,
  );
  await cdp.assertUnoccluded(markerFlagSel);
  const markerTime = await cdp.evalJs(`
    const el = document.querySelector(${JSON.stringify(markerFlagSel)});
    const attr = el?.getAttribute("data-marker-time");
    return attr !== null && attr !== "" ? Number(attr) : null;
  `);
  if (markerTime !== null) {
    assert(
      isQuantizedToTimescale(markerTime, markerTargetMeta.precisionStep),
      `Marker timestamp ${markerTime} not quantized to precisionStep=${markerTargetMeta.precisionStep}`,
    );
  }

  // Move C1 elsewhere, then click marker flag to jump C1 back to marker!
  await cdp.realClick({ x: box.left + box.width * 0.75, y: plotY }, { settleMs: 100 });
  await cdp.realClick(markerFlagSel);
  await sleep(120);
  const afterMarkerJump = await getWaveformMeta(cdp, baseUrl);
  if (markerTime !== null) {
    assert(
      afterMarkerJump.c1 === markerTime,
      `Clicking marker flag did not jump C1 to marker time ${markerTime} (got C1=${afterMarkerJump.c1})`,
    );
  }

  // Open Markers panel & verify marker listed + test .svppw layout roundtrip
  const markersToggleSel = '[data-testid="wave-markers-toggle"]';
  const hasMarkersToggle = await cdp.evalJs(`return !!document.querySelector(${JSON.stringify(markersToggleSel)});`);
  if (hasMarkersToggle) {
    await cdp.realClick(markersToggleSel, { verifyUnoccluded: true });
    await sleep(100);
  }
  await cdp.waitForSelector('[data-testid="wave-markers-panel"]', 4000);
  await cdp.assertUnoccluded('[data-testid="wave-markers-panel"]');

  // Test .svppw load roundtrip with a canonical v1 payload including markers & analog config
  const roundtripPayload = JSON.stringify({
    schema: "svpp.wave_layout/1",
    version: 1,
    signals: ["x_origin_pipe.clk", "x_origin_pipe.rst_n", "x_origin_pipe.data_in"],
    groups: [],
    signalConfigs: {
      "x_origin_pipe.data_in": { radix: "hex", displayMode: "digital" },
    },
    expandedBuses: [],
    radix: "hex",
    markers: [{ id: "m-e2e-rt", label: "E2E-RT", time: markerTime ?? 10, color: "#ff9500" }],
  });
  await cdp.evalJs(`
    const inp = document.querySelector('[data-testid="svppw-file-input"]');
    if (inp) {
      const file = new File([${JSON.stringify(roundtripPayload)}], "e2e_roundtrip.svppw", { type: "application/json" });
      const dt = new DataTransfer();
      dt.items.add(file);
      inp.files = dt.files;
      inp.dispatchEvent(new Event("change", { bubbles: true }));
    }
  `);
  await sleep(220);

  // Verify roundtrip preserved marker
  const rtMarkerCount = await cdp.evalJs(
    `return document.querySelectorAll('[data-testid="wave-marker-flag"], [data-testid^="wave-marker-flag-"]').length;`,
  );
  assert(rtMarkerCount >= 1, "Expected >=1 marker flag after .svppw layout roundtrip");

  // Delete a marker from markers panel if delete button present
  const deletedMarker = await cdp.evalJs(`
    const panel = document.querySelector('[data-testid="wave-markers-panel"]');
    const delBtn = panel?.querySelector('[data-testid^="wave-marker-delete-"], button[aria-label*="Delete"], button[title*="Delete"]');
    if (!delBtn) return false;
    delBtn.setAttribute("data-e2e-del-marker", "1");
    return true;
  `);
  if (deletedMarker) {
    await cdp.realClick('[data-e2e-del-marker="1"]');
    await sleep(100);
  }
  // Close markers popover if toggled open
  if (hasMarkersToggle) {
    const stillOpen = await cdp.evalJs(`return !!document.querySelector('[data-testid="wave-markers-panel"]');`);
    if (stillOpen) await cdp.realKey("Escape");
    await sleep(80);
  }

  // 4E. Value / Edge / X-Z Search Bar
  await cdp.waitForSelector('[data-testid="wave-search-bar"]', 4000);
  // Select a signal row first
  await cdp.realClick('[data-testid="trace-row-x_origin_pipe.data_in"]');
  await sleep(60);
  const searchModeSel = '[data-testid="wave-search-mode"]';
  const searchNextSel = '[data-testid="wave-search-next"]';
  const hasSearchMode = await cdp.evalJs(`return !!document.querySelector(${JSON.stringify(searchModeSel)});`);
  if (hasSearchMode) {
    const xzOpt = await cdp.evalJs(`
      const sel = document.querySelector(${JSON.stringify(searchModeSel)});
      const opts = Array.from(sel.options).map((o) => o.value);
      return opts.find((v) => /edge|any|xz|rising/i.test(v)) || opts[0] || null;
    `);
    if (xzOpt) await cdp.selectOption(searchModeSel, xzOpt);
  }
  await cdp.realClick(searchNextSel, { verifyUnoccluded: true });
  await sleep(120);
  const afterSearch = await getWaveformMeta(cdp, baseUrl);
  if (afterSearch.c1 !== null) {
    assert(
      isQuantizedToTimescale(afterSearch.c1, afterSearch.precisionStep),
      `Search jumped C1 to non-quantized timestamp ${afterSearch.c1}`,
    );
  }

  // 4F. Portal Trace Context Menu: Radix Switch + Analog Display Mode + Layer 3 Pixel Delta
  const busRowSel = '[data-testid="trace-row-x_origin_pipe.data_in"]';
  const canvasDigitalHash = await cdp.evalJs(`
    const c = document.querySelector(${JSON.stringify(canvasSel)});
    return c.toDataURL("image/png");
  `);

  await cdp.realRightClick(busRowSel);
  await cdp.waitForSelector('[data-testid="trace-context-menu"]', 4000);
  await cdp.assertUnoccludedMenuItems('[data-testid="trace-context-menu"]');
  await cdp.realClick('[data-testid="ctx-radix-dec"]', { verifyUnoccluded: true });
  await sleep(100);
  const decVal = await cdp.evalJs(
    `return document.querySelector('[data-testid="trace-val-x_origin_pipe.data_in"]')?.textContent?.trim() ?? "";`,
  );
  assert(!decVal.includes("8'h8'h") && !decVal.includes("0x8'h"), `Double radix prefix detected: ${decVal}`);

  // Toggle Analog display mode via Portal context menu
  await cdp.realRightClick(busRowSel);
  await cdp.waitForSelector('[data-testid="trace-context-menu"]', 4000);
  await cdp.realClick('[data-testid="ctx-mode-analog"]', { verifyUnoccluded: true });
  await sleep(160);
  const modeAttr = await cdp.evalJs(
    `return document.querySelector(${JSON.stringify(busRowSel)})?.getAttribute("data-display-mode") ?? "";`,
  );
  assert(modeAttr.startsWith("analog"), `Expected analog display mode, got "${modeAttr}"`);

  const canvasAnalogHash = await cdp.evalJs(`
    const c = document.querySelector(${JSON.stringify(canvasSel)});
    return c.toDataURL("image/png");
  `);
  assert(
    canvasDigitalHash !== canvasAnalogHash,
    "Switching trace from Digital to Analog did not change rendered waveform canvas pixels!",
  );

  // Restore Digital + Hex
  await cdp.realRightClick(busRowSel);
  await cdp.waitForSelector('[data-testid="trace-context-menu"]', 4000);
  await cdp.realClick('[data-testid="ctx-mode-digital"]', { verifyUnoccluded: true });
  await sleep(80);
  await cdp.realRightClick(busRowSel);
  await cdp.waitForSelector('[data-testid="trace-context-menu"]', 4000);
  await cdp.realClick('[data-testid="ctx-radix-hex"]', { verifyUnoccluded: true });
  await sleep(80);

  // 4G. Snap-to-Edge toggle & Delta-Cycle popover
  const snapSel = '[data-testid="wave-snap-edge-toggle"]';
  await cdp.waitForSelector(snapSel, 4000);
  const pressedBefore = await cdp.evalJs(`return document.querySelector(${JSON.stringify(snapSel)})?.getAttribute("aria-pressed");`);
  await cdp.realClick(snapSel, { verifyUnoccluded: true });
  const pressedAfter = await cdp.evalJs(`return document.querySelector(${JSON.stringify(snapSel)})?.getAttribute("aria-pressed");`);
  assert(
    pressedBefore !== pressedAfter,
    `wave-snap-edge-toggle did not toggle aria-pressed (${pressedBefore} -> ${pressedAfter})`,
  );

  const deltaBtnSel = '[data-testid="wave-delta-btn"]';
  await cdp.waitForSelector(deltaBtnSel, 4000);
  await cdp.realClick(deltaBtnSel, { verifyUnoccluded: true });
  await cdp.waitForSelector('[data-testid="wave-delta-popover"]', 4000);
  await cdp.assertUnoccluded('[data-testid="wave-delta-popover"]');
  await cdp.realKey("Escape");
  await sleep(80);

  return {
    canvasBitmap: `${canvasStats.bitmapWidth}x${canvasStats.bitmapHeight}`,
    distinctColors: canvasStats.distinctColors,
    sampledC1,
    c2: c2Meta.c2,
    precisionStep: c2Meta.precisionStep,
    zoomRatio: Math.round((spanAfter / spanBefore) * 100) / 100,
    analogPixelDeltaVerified: true,
  };
}

// -----------------------------------------------------------------------------
// Suite 5: Full Workbench Control & Live C++23 Kernel Suite (F-42 .. F-50)
// -----------------------------------------------------------------------------

export async function runWorkbenchSuite(cdp, baseUrl) {
  // 5A. Sim Transport real clicks (Reset, Step Δ, Step Time, Run +50t, Run to End)
  await cdp.realClick('[data-testid="tb-sim-reset"]', { verifyUnoccluded: true });
  await cdp.waitForCondition(
    "sim reset to t=0",
    `return (document.querySelector('[data-testid="sim-clock-pill"]')?.textContent ?? "").includes("t=0");`,
    5000,
  );
  await cdp.realClick('[data-testid="tb-sim-step-delta"]', { verifyUnoccluded: true });
  await sleep(120);
  await cdp.realClick('[data-testid="tb-sim-step-time"]', { verifyUnoccluded: true });
  await sleep(120);
  await cdp.realClick('[data-testid="tb-sim-run-50"]', { verifyUnoccluded: true });
  await cdp.waitForCondition(
    "sim advanced past t=0",
    `const txt = document.querySelector('[data-testid="sim-clock-pill"]')?.textContent ?? "";
     const m = txt.match(/t=(\\d+)/);
     const resetBtn = document.querySelector('[data-testid="tb-sim-reset"]');
     return m && Number(m[1]) >= 20 && resetBtn && !resetBtn.disabled;`,
    6000,
  );

  await cdp.realClick('[data-testid="tb-sim-reset"]');
  await cdp.waitForCondition(
    "sim reset before run-to-end",
    `const btn = document.querySelector('[data-testid="tb-sim-run-end"]');
     return (document.querySelector('[data-testid="sim-clock-pill"]')?.textContent ?? "").includes("t=0") && btn && !btn.disabled;`,
    5000,
  );
  await cdp.realClick('[data-testid="tb-sim-run-end"]', { verifyUnoccluded: true });
  await cdp.waitForCondition(
    "sim ran to end",
    `const txt = document.querySelector('[data-testid="sim-clock-pill"]')?.textContent ?? "";
     const m = txt.match(/t=(\\d+)/);
     return m && Number(m[1]) >= 50;`,
    6000,
  );

  // 5B. Toolbar Zoom, Theme Toggle, Command Palette, Shortcut Sheet
  await cdp.realClick('[data-testid="tb-zoom-in"]', { verifyUnoccluded: true });
  await cdp.realClick('[data-testid="tb-zoom-out"]', { verifyUnoccluded: true });
  await cdp.realClick('[data-testid="tb-zoom-fit"]', { verifyUnoccluded: true });

  const themeBefore = await cdp.evalJs(`return document.documentElement.dataset.theme || "";`);
  await cdp.realClick('[data-testid="tb-theme-toggle"]', { verifyUnoccluded: true });
  const themeAfter = await cdp.evalJs(`return document.documentElement.dataset.theme || "";`);
  assert(themeBefore !== themeAfter, `Theme toggle did not switch theme (${themeBefore} -> ${themeAfter})`);
  await cdp.selectOption('[data-testid="theme-switcher"]', "graphite-mono-light");

  await cdp.realClick('[data-testid="tb-command-palette"]', { verifyUnoccluded: true });
  const palSel = await cdp.waitForAnySelector(['.palette-modal', '[role="dialog"]'], 4000);
  await cdp.assertUnoccluded(palSel);
  await cdp.realKey("Escape");
  await sleep(100);

  await cdp.realClick('[data-testid="tb-shortcuts"]', { verifyUnoccluded: true });
  const shSel = await cdp.waitForAnySelector(['.shortcut-modal', '[role="dialog"]'], 4000);
  await cdp.assertUnoccluded(shSel);
  await cdp.realKey("Escape");
  await sleep(100);

  // 5C. Dedicated Verification Panels (Coverage, Power, Assertions, Diagnostics) + Layout check
  const panels = [
    { btn: "tb-panel-coverage", panel: "coverage-panel" },
    { btn: "tb-panel-power", panel: "power-panel" },
    { btn: "tb-panel-assertions", panel: "assertions-panel" },
    { btn: "tb-panel-diagnostics", panel: "diagnostics-panel" },
  ];
  for (const p of panels) {
    await cdp.realClick(`[data-testid="${p.btn}"]`, { verifyUnoccluded: true });
    await cdp.waitForSelector(`[data-testid="${p.panel}"]`, 5000);
    await assertNoButtonCollisions(cdp, `[data-testid="${p.panel}"]`, {
      label: p.panel,
      checkHorizontalClip: true,
    });
  }

  // Verify Coverage panel populated real metric
  await cdp.realClick('[data-testid="tb-panel-coverage"]');
  await cdp.waitForSelector('[data-testid="coverage-panel"]', 4000);
  const covLine = await cdp.evalJs(
    `return document.querySelector('[data-testid="cov-metric-line"]')?.textContent ?? "";`,
  );
  assert(covLine.includes("%"), `Coverage line metric missing %: "${covLine}"`);

  // 5D. Live Breakpoints & Force/Release roundtrip against C++23 kernel
  await cdp.realClick('[data-testid="tb-breakpoints"]', { verifyUnoccluded: true });
  await cdp.waitForSelector('[data-testid="breakpoints-panel"]', 5000);
  await assertNoButtonCollisions(cdp, '[data-testid="breakpoints-panel"]', { label: "breakpoints-panel" });

  await cdp.selectOption('[data-testid="bp-kind-select"]', "time");
  await cdp.realType("25", { selector: '[data-testid="bp-time-input"]', clearFirst: true });
  await cdp.realClick('[data-testid="bp-add-submit"]', { verifyUnoccluded: true });
  await cdp.waitForSelector('[data-testid="bp-row-1"]', 5000);

  const bpResp = await fetch(`${baseUrl}/rpc/breakpoints`, {
    method: "POST",
    headers: { "Content-Type": "application/json" },
    body: "{}",
  });
  const bpJson = await bpResp.json();
  assert(
    Array.isArray(bpJson.breakpoints) && bpJson.breakpoints.some((b) => b.kind === "time" && b.time === 25),
    `Host /rpc/breakpoints missing @25 breakpoint: ${JSON.stringify(bpJson)}`,
  );

  await cdp.realClick('[data-testid="bp-toggle-1"]');
  await sleep(100);
  await cdp.realClick('[data-testid="bp-delete-1"]');
  await cdp.waitForCondition(
    "breakpoint deleted",
    `return !document.querySelector('[data-testid="bp-row-1"]');`,
    4000,
  );

  // Force 8'hAA -> verify forced_count === 1 -> Release -> verify forced_count === 0
  await cdp.selectOption('[data-testid="bp-force-signal"]', "x_origin_pipe.data_in");
  await cdp.realType("8'hAA", { selector: '[data-testid="bp-force-value"]', clearFirst: true });
  await cdp.realClick('[data-testid="bp-force-apply"]', { verifyUnoccluded: true });
  await cdp.waitForSelector('[data-testid="active-force-x_origin_pipe.data_in"]', 5000);

  const sum1 = await (
    await fetch(`${baseUrl}/rpc/get_workspace_summary`, {
      method: "POST",
      headers: { "Content-Type": "application/json" },
      body: "{}",
    })
  ).json();
  assert(sum1.sim_control?.forced_count === 1, `Expected forced_count=1, got ${sum1.sim_control?.forced_count}`);

  await cdp.realClick('[data-testid="release-force-x_origin_pipe.data_in"]');
  await cdp.waitForCondition(
    "active force released",
    `return !document.querySelector('[data-testid="active-force-x_origin_pipe.data_in"]');`,
    4000,
  );
  const sum2 = await (
    await fetch(`${baseUrl}/rpc/get_workspace_summary`, {
      method: "POST",
      headers: { "Content-Type": "application/json" },
      body: "{}",
    })
  ).json();
  assert(sum2.sim_control?.forced_count === 0, `Expected forced_count=0 after release, got ${sum2.sim_control?.forced_count}`);

  // 6D. svSource Breakpoint Scroll-Position Preservation (adding a breakpoint must NOT jump to top)
  const srcTabClicked = await cdp.evalJs(`
    const tabs = Array.from(document.querySelectorAll('.dv-default-tab-content'));
    const tab = tabs.find((t) => (t.textContent || "").trim() === "svSource");
    if (tab) { tab.click(); return true; }
    return false;
  `);
  if (srcTabClicked) {
    await sleep(120);
    const scrollCheck = await cdp.evalJs(`
      const scroller = document.querySelector('[data-testid="source-view"] .cm-scroller');
      if (!scroller) return { ok: false, reason: "no scroller" };
      const maxScroll = Math.max(0, scroller.scrollHeight - scroller.clientHeight);
      if (maxScroll < 8) return { ok: true, skipped: true, maxScroll };
      scroller.scrollTop = Math.min(maxScroll, Math.max(20, Math.floor(maxScroll * 0.8)));
      const before = scroller.scrollTop;
      const gutters = Array.from(document.querySelectorAll('[data-testid="source-view"] .cm-bp-gutter .cm-gutterElement'));
      const target = gutters[gutters.length - 1];
      if (!target) return { ok: false, reason: "no bp gutter" };
      target.dispatchEvent(new MouseEvent("mousedown", { bubbles: true, cancelable: true, button: 0 }));
      return { ok: true, skipped: false, before };
    `);
    assert(scrollCheck.ok, `svSource breakpoint scroll test setup failed: ${JSON.stringify(scrollCheck)}`);
    if (!scrollCheck.skipped) {
      await sleep(220);
      const afterScroll = await cdp.evalJs(`
        const scroller = document.querySelector('[data-testid="source-view"] .cm-scroller');
        return scroller ? scroller.scrollTop : -1;
      `);
      assert(
        Math.abs(afterScroll - scrollCheck.before) <= 2,
        `svSource jumped scrollTop when adding breakpoint: before=${scrollCheck.before}, after=${afterScroll}`,
      );
      // Clean up the added line breakpoint so state stays clean
      await cdp.evalJs(`
        const gutters = Array.from(document.querySelectorAll('[data-testid="source-view"] .cm-bp-gutter .cm-gutterElement'));
        const target = gutters[gutters.length - 1];
        target?.dispatchEvent(new MouseEvent("mousedown", { bubbles: true, cancelable: true, button: 0 }));
      `);
      await sleep(120);
    }
  }

  return { simTransport: true, panelsVerified: panels.length, breakpointsAndForceRoundtrip: true };
}
