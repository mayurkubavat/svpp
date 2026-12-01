// Standalone Launchpad (`WelcomePane`): drag-and-drop `.sv`/`.vcd`/`.fst`,
// runnable demos, and live loopback AI driver / MCP snippet.

import { useState } from "react";
import type { DemoKey } from "../types";
import { Logo } from "./Logo";

const DEMOS: { key: DemoKey; title: string; file: string; desc: string }[] = [
  {
    key: "x-origin",
    title: "X-Origin Pipeline Bug",
    file: "demo/x_origin_pipe.sv",
    desc: "Uninitialized stage1_q omitted from !rst_n branch, propagating X into data_out with live HITL card.",
  },
  {
    key: "counter",
    title: "8-bit Sync Counter",
    file: "demo/counter_top.sv",
    desc: "Clean synchronous counter with enable/wrap for inspecting driver cones and bus radices.",
  },
  {
    key: "tristate",
    title: "Tri-State Bus Contention",
    file: "demo/tristate_top.sv",
    desc: "Multi-driver tri-state bus exhibiting high-Z floating intervals and X contention.",
  },
];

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

  const driverCmd = driverPort ? `curl -s http://127.0.0.1:${driverPort}/ui/state` : "";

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
          onLoadFile(withPath.path || file.name);
        }
      }}
    >
      <div className="welcome-card">
        <div className="welcome-hero">
          <Logo size={44} />
          <div>
            <h1 className="welcome-title">SV++</h1>
            <p className="welcome-subtitle muted">
              C++23 IEEE 1800-2023 Simulator · svTree · svWave · svSource · svCone · svCov
            </p>
          </div>
          <span className="spacer" />
          <button type="button" className="btn" onClick={onReturnToWorkbench}>
            Back to Workbench
          </button>
          <button type="button" className="btn" onClick={onOpenPalette}>
            Commands <kbd className="palette-kbd mono">⌘K</kbd>
          </button>
        </div>

        <form
          className="welcome-open-row"
          onSubmit={(e) => {
            e.preventDefault();
            if (customPath.trim()) onLoadFile(customPath.trim());
          }}
        >
          <input
            className="welcome-input mono"
            placeholder="Open .sv / .v simulation or .vcd / .fst waveform, or drop file here…"
            aria-label="Open file path"
            value={customPath}
            onChange={(e) => setCustomPath(e.target.value)}
          />
          <button type="button" className="btn" onClick={onPickFile}>
            Browse…
          </button>
          <button type="submit" className="btn welcome-primary-btn" disabled={!customPath.trim()}>
            Load &amp; Simulate
          </button>
        </form>

        <div className="welcome-grid">
          <section className="welcome-section" aria-label="Runnable demos">
            <h2 className="welcome-h2">Runnable SystemVerilog Demos</h2>
            <div className="welcome-templates">
              {DEMOS.map((d) => (
                <button
                  key={d.key}
                  type="button"
                  className="welcome-tpl-btn"
                  onClick={() => onLoadDemo(d.key)}
                >
                  <span className="strong">{d.title}</span>
                  <span className="small muted">{d.desc}</span>
                  <span className="mono small dim">{d.file}</span>
                </button>
              ))}
            </div>
          </section>

          {driverPort && driverPort > 0 ? (
            <section className="welcome-section welcome-ai-box" aria-label="Live AI driver">
              <h2 className="welcome-h2">Live AI Driver &amp; MCP App</h2>
              <p className="small muted">
                External agents can inspect <code>svpp.ui_state/1</code>, drive cursors/cones, and propose HITL decision cards in real time over the local loopback driver.
              </p>
              <div className="welcome-mcp-row">
                <code className="welcome-code">{driverCmd}</code>
                <button
                  type="button"
                  className="btn small"
                  onClick={() => {
                    navigator.clipboard?.writeText(driverCmd).then(() => {
                      setCopied(true);
                      setTimeout(() => setCopied(false), 1600);
                    }).catch(() => {});
                  }}
                >
                  {copied ? "Copied" : "Copy"}
                </button>
              </div>
            </section>
          ) : inProcessBridge ? (
            <section className="welcome-section welcome-ai-box" aria-label="Sandboxed native engine">
              <h2 className="welcome-h2">Native Sandboxed Engine</h2>
              <p className="small muted">
                Running offline on-device via the in-process C++23 simulation bridge with zero open listening ports. Use <strong>Browse…</strong> or <strong>File → Open Folder…</strong> to load local SystemVerilog projects, waveforms, or layouts.
              </p>
            </section>
          ) : (
            <section className="welcome-section welcome-ai-box" aria-label="Local workbench">
              <h2 className="welcome-h2">Offline Verification Workbench</h2>
              <p className="small muted">
                Load a built-in demo or click <strong>Browse…</strong> to open local SystemVerilog, VCD/FST waveform, or layout files.
              </p>
            </section>
          )}
        </div>
      </div>
    </div>
  );
}
