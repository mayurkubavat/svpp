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
    title: "1. Waveform Navigation",
    subtitle: "Inspect 4-state transitions, multi-bit buses, and dual cursors",
    items: [
      { keys: "Wheel", label: "Zoom waveform centered on pointer" },
      { keys: "Drag", label: "Pan waveform horizontally across time" },
      { keys: "Click", label: "Place primary cursor C1 and update live values" },
      { keys: "Shift+Click", label: "Place secondary cursor C2 and measure Δt" },
      { keys: "+ / - / F", label: "Zoom in, zoom out, or fit entire trace" },
      { keys: "⌘S / Ctrl+S", label: "Save .svppw waveform layout (traces, groups, radix, cursors)" },
      { keys: "Right-Click", label: "Open Trace Context Menu (Radix, Color, Analog, Group, Force)" },
    ],
  },
  {
    title: "2. Simulation & Interactive Debug",
    subtitle: "Live stepping, counterfactual What-If probes, forces, and breakpoints",
    items: [
      { keys: "R", label: "Reset live simulation to t=0" },
      { keys: "F7 / F8", label: "Step Δ cycle / Step next timestamp" },
      { keys: "F5 / ⇧F5 / ⇧F6", label: "Run +50t / Run to End / Stop-Pause" },
      { keys: "W / B", label: "Open What-If & Force Drawer / Breakpoints Panel" },
      { keys: "C / X / D", label: "Causal Cone / Find X-Origin / Diff Traces" },
    ],
  },
  {
    title: "3. AI Driver & Local Ollama",
    subtitle: "Live loopback 127.0.0.1:7474 control + bounded evidence copilot",
    items: [
      { keys: "Driver", label: "POST /ui/command pushes real-time svpp://ui-state updates", api: "127.0.0.1:7474" },
      { keys: "HITL", label: "Resolve or dismiss agent-proposed decision cards with notes" },
      { keys: "Diagnose", label: "Send bounded svpp.evidence/1 packet to local Ollama" },
    ],
  },
  {
    title: "4. Workbench Controls",
    subtitle: "Dockview layouts, themes, and universal command palette",
    items: [
      { keys: "⌘K / Ctrl+K", label: "Open Command Palette" },
      { keys: "⌘O / Ctrl+O", label: "Open .sv / .vcd / .fst file" },
      { keys: "T", label: "Cycle Studio color theme" },
      { keys: "?", label: "Toggle this keyboard & workflow sheet" },
      { keys: "Esc", label: "Close active modal or menu" },
    ],
  },
];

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
