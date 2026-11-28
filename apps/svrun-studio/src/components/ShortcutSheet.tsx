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
    ],
  },
  {
    title: "2. Deterministic Causality & X-Origin",
    subtitle: "Trace root causes back through RTL processes and branch predicates",
    items: [
      { keys: "Cone", label: "Compute backward active_driver_cone in ELK.js schematic", api: "POST /evidence/cone" },
      { keys: "X?", label: "Trace exact X-birth timestamp and injection kind", api: "POST /evidence/x-origin" },
      { keys: "Diff", label: "Compare Reference vs DUT trace for T_div and X-guard", api: "POST /evidence/diff" },
    ],
  },
  {
    title: "3. AI Driver & Local Ollama",
    subtitle: "Live loopback 127.0.0.1:7474 control + bounded evidence copilot",
    items: [
      { keys: "Driver", label: "POST /ui/command pushes real-time svrun://ui-state updates", api: "127.0.0.1:7474" },
      { keys: "HITL", label: "Resolve or dismiss agent-proposed decision cards with notes" },
      { keys: "Diagnose", label: "Send bounded svrun.evidence/1 packet to local Ollama" },
    ],
  },
  {
    title: "4. Workbench Controls",
    subtitle: "Dockview layouts, themes, and universal command palette",
    items: [
      { keys: "⌘K / Ctrl+K", label: "Open Command Palette" },
      { keys: "⌘O / Ctrl+O", label: "Open .sv / .vcd / .fst file" },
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
              SVRun Studio — Keyboard & Verification Workflow Guide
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
