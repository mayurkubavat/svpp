// Keyboard & Verification Workflow Shortcut Sheet (`?`).

import { useEffect, useRef } from "react";
import { trapFocusKeyDown } from "../focusTrap";

interface GuideGroup {
  title: string;
  subtitle: string;
  items: { keys: string; label: string; api?: string }[];
}

const GUIDE_GROUPS: GuideGroup[] = [
  {
    title: "1. Waveform Navigation (svWave)",
    subtitle: "Inspect 4-state transitions, multi-bit buses, groups, and dual cursors",
    items: [
      { keys: "↑ / ↓ / Home / End / PgUp / PgDn", label: "Walk signals, expanded bits, and groups (auto-scroll)" },
      { keys: "← / →  (⇧← / ⇧→)", label: "Pan waveform 15% (or step C1 by 1 tick); collapse/expand group" },
      { keys: "Enter", label: "Expand or collapse focused multi-bit bus or signal group" },
      { keys: "Alt+↑ / Alt+↓", label: "Reorder selected signal up or down in the trace list" },
      { keys: "G / ⇧G", label: "Create new signal group or nested subgroup" },
      { keys: "Tab / ⇧Tab", label: "Jump C1 to next or previous transition edge on selected signal" },
      { keys: "+ / - / F / M", label: "Zoom in, zoom out, fit trace, or drop cursor marker" },
      { keys: "⌘F / Ctrl+F", label: "Focus svWave value / edge / X-Z search input" },
      { keys: "⇧F10 / Right-Click", label: "Open Trace Context Menu (↑↓ arrows + h/b/u/s/o/a radix keys)" },
      { keys: "⌘S / Ctrl+S", label: "Save .svppw waveform layout (traces, groups, radix, cursors)" },
    ],
  },
  {
    title: "2. Simulation, svSource & svCone",
    subtitle: "Live stepping, RTL source jumps, causal schematics, and breakpoints",
    items: [
      { keys: "R", label: "Reset live simulation to t=0" },
      { keys: "F7 / F8", label: "Step Δ cycle / Step next timestamp" },
      { keys: "F5 / ⇧F5 / ⇧F6", label: "Run +50t / Run to End / Stop-Pause" },
      { keys: "F9 / ⌘⇧B", label: "Toggle line breakpoint on current svSource line" },
      { keys: "⌘G / Ctrl+G", label: "Go to line number in svSource" },
      { keys: "Alt+← / Alt+→", label: "Switch between open RTL files in svSource" },
      { keys: "W / B / C / X / D", label: "What-If / Breakpoints / Causal Cone / X-Origin / Diff" },
      { keys: "Arrows / Enter / +-0", label: "Walk svCone DAG nodes, jump to source/wave, and zoom" },
    ],
  },
  {
    title: "3. svAgent & Local Ollama",
    subtitle: "Keyboard-first slash commands, @mentions, prompt history, and live control",
    items: [
      { keys: "/ then ↑↓ / Tab / Enter", label: "Select and run slash commands (/diagnose, /cone, /xorigin, /explain)" },
      { keys: "@ then ↑↓ / Tab / Enter", label: "Autocomplete and insert @signal, @file, or @C1/@C2 chips" },
      { keys: "↑ / ↓ (empty composer)", label: "Recall previous prompts from session history" },
      { keys: "⇧Tab", label: "Toggle Agent (auto-tool) vs Ask (HITL approval) mode" },
      { keys: "Esc", label: "Dismiss autocomplete popover or cancel active generation" },
      ...(typeof window !== "undefined" &&
      (window as unknown as { __SVPP_IN_PROCESS_BRIDGE__?: boolean }).__SVPP_IN_PROCESS_BRIDGE__
        ? []
        : [
            {
              keys: "Driver",
              label: "POST /ui/command pushes real-time svpp://ui-state updates",
              api: "127.0.0.1:7474",
            },
          ]),
    ],
  },
  {
    title: "4. Workbench, svTree & Inspector Panels",
    subtitle: "Pane focus, Dockview tab cycling, filters, and list navigation",
    items: [
      { keys: "⌘1–⌘5 / Ctrl+1–5", label: "Focus svTree (1), svWave (2), svSource (3), svCone (4), svAgent (5)" },
      { keys: "Ctrl+PgUp / PgDn", label: "Cycle Dockview tabs in active pane group (also ⌘⇧[ / ⌘⇧])" },
      { keys: "/ (in svTree or panels)", label: "Focus filter search box; Esc clears and returns to list" },
      { keys: "↑ / ↓ / Home / End / Enter", label: "Walk rows and jump to source/wave in svCov, svPower, svAssert, svDiag, svDebug, svUVM, svConsole" },
      { keys: "⌘K / Ctrl+K · ⌘O", label: "Open Command Palette · Open .sv / .vcd / .fst file" },
      { keys: "T / ? / Esc", label: "Cycle color theme · Toggle this sheet · Close modal or menu" },
    ],
  },
];

/** Accessible modal reference sheet listing SV++ keyboard shortcuts and gestures. */
export function ShortcutSheet({ open, onClose }: { open: boolean; onClose: () => void }) {
  const closeBtnRef = useRef<HTMLButtonElement>(null);
  const dialogRef = useRef<HTMLDivElement>(null);
  const prevFocus = useRef<HTMLElement | null>(null);
  const onCloseRef = useRef(onClose);
  onCloseRef.current = onClose;

  useEffect(() => {
    if (open) {
      prevFocus.current = document.activeElement as HTMLElement | null;
      closeBtnRef.current?.focus();
      const onGlobalKey = (e: KeyboardEvent) => {
        if (e.key === "Escape") {
          e.preventDefault();
          e.stopPropagation();
          onCloseRef.current();
        } else if (e.key === "Tab") {
          if (trapFocusKeyDown(dialogRef.current, e)) e.stopPropagation();
        }
      };
      window.addEventListener("keydown", onGlobalKey, true);
      return () => window.removeEventListener("keydown", onGlobalKey, true);
    } else if (prevFocus.current) {
      if (document.contains(prevFocus.current)) prevFocus.current.focus();
      prevFocus.current = null;
    }
  }, [open]);

  if (!open) return null;

  return (
    <div
      className="palette-backdrop"
      onMouseDown={(e) => {
        if (e.target === e.currentTarget) onClose();
      }}
    >
      <div
        ref={dialogRef}
        className="shortcut-modal"
        role="dialog"
        aria-modal="true"
        aria-labelledby="shortcut-sheet-title"
      >
        <div className="shortcut-head">
          <div>
            <h2 id="shortcut-sheet-title" className="shortcut-title">
              SV++ — Keyboard & Verification Workflow Guide
            </h2>
            <p className="shortcut-sub dim small">
              4-state simulation waveforms, deterministic causal cones, and AI-steered HITL debug.
            </p>
          </div>
          <button
            ref={closeBtnRef}
            type="button"
            className="btn small"
            onClick={onClose}
            aria-label="Close shortcut guide"
          >
            Esc
          </button>
        </div>

        <div className="shortcut-grid">
          {GUIDE_GROUPS.map((g) => (
            <section key={g.title} className="shortcut-section">
              <h3 className="shortcut-h3">{g.title}</h3>
              <p className="shortcut-desc dim small">{g.subtitle}</p>
              <dl className="shortcut-list">
                {g.items.map((it) => (
                  <div key={it.keys + it.label} className="shortcut-row">
                    <dt>
                      <kbd className="palette-kbd mono">{it.keys}</kbd>
                    </dt>
                    <dd>
                      <span>{it.label}</span>
                      {it.api && <code className="shortcut-api mono">{it.api}</code>}
                    </dd>
                  </div>
                ))}
              </dl>
            </section>
          ))}
        </div>
      </div>
    </div>
  );
}
