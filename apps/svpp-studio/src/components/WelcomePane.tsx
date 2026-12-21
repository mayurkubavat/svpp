// Standalone Launchpad (`WelcomePane`): one-click open/resume/command actions,
// drag-and-drop `.sv`/`.vcd`/`.fst`, 3-column runnable demos, recent sessions,
// keyboard shortcuts, and optional live loopback AI driver snippet.

import { useEffect, useRef, useState } from "react";
import type { DemoKey } from "../types";
import { Logo } from "./Logo";

/** Recent workspace entry persisted in `localStorage` for quick reopening. */
export interface RecentEntry {
  kind: "file" | "demo";
  label: string;
  target: string;
  demo?: DemoKey;
}

const RECENT_SESSIONS_KEY = "svpp-recent-sessions";
const MAX_RECENTS = 5;

function loadRecents(): RecentEntry[] {
  try {
    const raw = window.localStorage?.getItem(RECENT_SESSIONS_KEY);
    if (!raw) return [];
    const parsed = JSON.parse(raw);
    if (!Array.isArray(parsed)) return [];
    return parsed
      .filter(
        (x): x is RecentEntry =>
          x &&
          (x.kind === "file" || x.kind === "demo") &&
          typeof x.label === "string" &&
          typeof x.target === "string",
      )
      .slice(0, MAX_RECENTS);
  } catch {
    return [];
  }
}

function saveRecent(entry: RecentEntry): RecentEntry[] {
  const next = [entry, ...loadRecents().filter((x) => x.target !== entry.target)].slice(0, MAX_RECENTS);
  try {
    window.localStorage?.setItem(RECENT_SESSIONS_KEY, JSON.stringify(next));
  } catch {
    // ignore storage failures in private browsing or jsdom
  }
  return next;
}

const DEMOS: { key: DemoKey; title: string; file: string; desc: string }[] = [
  {
    key: "x-origin",
    title: "X-Origin Pipeline Bug",
    file: "demo/x_origin_pipe.sv",
    desc: "Uninitialized stage1_q omitted from !rst_n branch, propagating X into data_out.",
  },
  {
    key: "counter",
    title: "8-bit Sync Counter",
    file: "demo/counter_top.sv",
    desc: "Synchronous counter with enable/wrap for inspecting driver cones and bus radices.",
  },
  {
    key: "tristate",
    title: "Tri-State Bus Contention",
    file: "demo/tristate_top.sv",
    desc: "Multi-driver tri-state bus exhibiting high-Z floating intervals and X contention.",
  },
];

const SHORTCUT_ROWS: { label: string; keys: string[] }[] = [
  { label: "Open simulation or waveform", keys: ["⌘", "O"] },
  { label: "Command palette", keys: ["⌘", "K"] },
  { label: "Hot reload design", keys: ["⇧", "⌘", "R"] },
  { label: "Save waveform layout", keys: ["⌘", "S"] },
];

/**
 * Standalone launchpad pane for opening files/demos, browsing recent sessions,
 * and viewing keyboard shortcuts.
 */
export function WelcomePane({
  driverPort,
  inProcessBridge = false,
  onLoadDemo,
  onLoadFile,
  onPickFile,
  onReturnToWorkbench,
  onOpenPalette,
}: {
  driverPort: number | null;
  inProcessBridge?: boolean;
  onLoadDemo: (demo: DemoKey) => void;
  onLoadFile: (path: string) => void;
  onPickFile: () => void;
  onReturnToWorkbench: () => void;
  onOpenPalette: () => void;
}) {
  const [dragging, setDragging] = useState(false);
  const [customPath, setCustomPath] = useState("");
  const [copied, setCopied] = useState(false);
  const [recents, setRecents] = useState<RecentEntry[]>(() => loadRecents());
  const copyTimerRef = useRef<ReturnType<typeof setTimeout> | null>(null);

  useEffect(() => {
    return () => {
      if (copyTimerRef.current !== null) {
        clearTimeout(copyTimerRef.current);
        copyTimerRef.current = null;
      }
    };
  }, []);

  const driverCmd = driverPort ? `curl -s http://127.0.0.1:${driverPort}/ui/state` : "";

  const openFile = (path: string) => {
    const clean = path.trim();
    if (!clean) return;
    const base = clean.split(/[/\\]/).pop() || clean;
    setRecents(saveRecent({ kind: "file", label: base, target: clean }));
    onLoadFile(clean);
  };

  const openDemo = (d: (typeof DEMOS)[number]) => {
    setRecents(saveRecent({ kind: "demo", label: d.title, target: d.file, demo: d.key }));
    onLoadDemo(d.key);
  };

  return (
    <div
      className={`welcome-pane ${dragging ? "drag-over" : ""}`}
      data-testid="welcome-pane"
      onDragOver={(e) => {
        e.preventDefault();
        setDragging(true);
      }}
      onDragLeave={() => setDragging(false)}
      onDrop={(e) => {
        e.preventDefault();
        setDragging(false);
        const file = e.dataTransfer.files?.[0];
        if (file) {
          const withPath = file as File & { path?: string };
          openFile(withPath.path || file.name);
        }
      }}
    >
      <div className="welcome-card">
        <div className="welcome-hero">
          <Logo size={40} />
          <div className="welcome-hero-copy">
            <h1 className="welcome-title">SV++</h1>
            <p className="welcome-subtitle muted">
              C++23 IEEE 1800-2023 Simulator · svTree · svWave · svSource · svCone · svCov
            </p>
          </div>
          <span className="spacer" />
          <span className="welcome-engine-badge mono">
            {driverPort && driverPort > 0
              ? `Loopback :${driverPort}`
              : inProcessBridge
                ? "Sandboxed C++23"
                : "Offline Workbench"}
          </span>
        </div>

        <div className="welcome-actions" aria-label="Quick actions">
          <button type="button" className="welcome-action-tile primary" onClick={onPickFile}>
            <svg width="16" height="16" viewBox="0 0 16 16" aria-hidden="true" fill="none" stroke="currentColor" strokeWidth="1.5" strokeLinecap="round" strokeLinejoin="round">
              <path d="M2 4.5A1.5 1.5 0 013.5 3h3l1.5 1.5h4.5A1.5 1.5 0 0114 6v5.5a1.5 1.5 0 01-1.5 1.5h-9A1.5 1.5 0 012 11.5v-7z" />
            </svg>
            <span className="welcome-action-text">
              <span className="strong">Open File or Wave</span>
              <span className="small muted">.sv, .v, .vcd, .fst, or .svppw</span>
            </span>
            <span className="palette-keys">
              <kbd className="palette-kbd mono">⌘</kbd>
              <kbd className="palette-kbd mono">O</kbd>
            </span>
          </button>

          <button type="button" className="welcome-action-tile" onClick={onReturnToWorkbench}>
            <svg width="16" height="16" viewBox="0 0 16 16" aria-hidden="true" fill="none" stroke="currentColor" strokeWidth="1.5" strokeLinecap="round" strokeLinejoin="round">
              <rect x="2" y="2.5" width="12" height="11" rx="1.5" />
              <path d="M6 2.5v11M6 8.5h8" />
            </svg>
            <span className="welcome-action-text">
              <span className="strong">Back to Workbench</span>
              <span className="small muted">Return to active waves and RTL</span>
            </span>
          </button>

          <button type="button" className="welcome-action-tile" onClick={onOpenPalette}>
            <svg width="16" height="16" viewBox="0 0 16 16" aria-hidden="true" fill="none" stroke="currentColor" strokeWidth="1.5" strokeLinecap="round">
              <circle cx="7" cy="7" r="4.5" />
              <path d="M10.5 10.5L14 14" />
            </svg>
            <span className="welcome-action-text">
              <span className="strong">Commands</span>
              <span className="small muted">Signals, layouts, and tools</span>
            </span>
            <span className="palette-keys">
              <kbd className="palette-kbd mono">⌘</kbd>
              <kbd className="palette-kbd mono">K</kbd>
            </span>
          </button>
        </div>

        <form
          className="welcome-open-row"
          onSubmit={(e) => {
            e.preventDefault();
            openFile(customPath);
          }}
        >
          <input
            className="welcome-input mono"
            placeholder="Paste path to .sv / .v simulation or .vcd / .fst waveform, or drop file here…"
            aria-label="Open file path"
            value={customPath}
            onChange={(e) => setCustomPath(e.target.value)}
          />
          <button type="submit" className="btn welcome-primary-btn" disabled={!customPath.trim()}>
            Load &amp; Simulate
          </button>
        </form>

        <section className="welcome-section" aria-label="Runnable demos">
          <h2 className="welcome-h2">Runnable SystemVerilog Demos</h2>
          <div className="welcome-demos-grid">
            {DEMOS.map((d) => (
              <button
                key={d.key}
                type="button"
                className="welcome-tpl-btn"
                onClick={() => openDemo(d)}
              >
                <span className="welcome-tpl-head">
                  <span className="strong">{d.title}</span>
                  <span className="welcome-tpl-run small">Run</span>
                </span>
                <span className="small muted">{d.desc}</span>
                <span className="mono small dim">{d.file}</span>
              </button>
            ))}
          </div>
        </section>

        <div className="welcome-lower-grid">
          <section className="welcome-section" aria-label="Recent sessions">
            <h2 className="welcome-h2">Recent Sessions</h2>
            {recents.length === 0 ? (
              <p className="welcome-empty small muted">
                Opened .sv designs, .vcd/.fst waveforms, and demos appear here for one-click reload.
              </p>
            ) : (
              <div className="welcome-recents">
                {recents.map((r) => (
                  <button
                    key={r.target}
                    type="button"
                    className="welcome-recent-row"
                    onClick={() => (r.kind === "demo" && r.demo ? onLoadDemo(r.demo) : onLoadFile(r.target))}
                  >
                    <span className="welcome-recent-kind mono">{r.kind === "demo" ? "DEMO" : "FILE"}</span>
                    <span className="strong ellipsis">{r.label}</span>
                    <span className="mono small muted ellipsis welcome-recent-path">{r.target}</span>
                  </button>
                ))}
              </div>
            )}
          </section>

          <section className="welcome-section" aria-label="Keyboard shortcuts">
            <h2 className="welcome-h2">Keyboard Shortcuts</h2>
            <div className="welcome-shortcuts">
              {SHORTCUT_ROWS.map((row) => (
                <div key={row.label} className="welcome-shortcut-row">
                  <span className="small">{row.label}</span>
                  <span className="palette-keys">
                    {row.keys.map((k, ki) => (
                      <kbd key={`${k}-${ki}`} className="palette-kbd mono">
                        {k}
                      </kbd>
                    ))}
                  </span>
                </div>
              ))}
            </div>
          </section>
        </div>

        {driverPort && driverPort > 0 && (
          <section className="welcome-driver-strip" aria-label="Live AI driver">
            <span className="small strong">Live AI Driver</span>
            <code className="welcome-code mono small">{driverCmd}</code>
            <button
              type="button"
              className="btn small"
              onClick={() => {
                navigator.clipboard?.writeText(driverCmd).then(() => {
                  setCopied(true);
                  if (copyTimerRef.current !== null) {
                    clearTimeout(copyTimerRef.current);
                  }
                  copyTimerRef.current = setTimeout(() => {
                    copyTimerRef.current = null;
                    setCopied(false);
                  }, 1600);
                }).catch(() => {});
              }}
            >
              {copied ? "Copied" : "Copy"}
            </button>
          </section>
        )}
      </div>
    </div>
  );
}
