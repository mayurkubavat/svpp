// Tabbed Evidence Packet JSON inspector (`svpp.evidence/1`),
// Rung 3 SC↔RTL `diff_traces` divergence table + runner, and Activity / `$display` Console.

import { useState } from "react";
import type { ConsoleEntry, DiffTracesPayload, EvidencePacket } from "../types";

type SubTab = "evidence" | "diff" | "console";

export function EvidenceConsole({
  evidence,
  consoleEntries,
  simStdout,
  onRunDiff,
  onJumpTime,
}: {
  evidence: EvidencePacket | null;
  consoleEntries: ConsoleEntry[];
  simStdout: string;
  onRunDiff: (refPath: string, dutPath?: string, clockSignal?: string) => void;
  onJumpTime: (time: number) => void;
}) {
  const [tab, setTab] = useState<SubTab>("evidence");
  const [refPath, setRefPath] = useState("");
  const [dutPath, setDutPath] = useState("");
  const [clockSig, setClockSig] = useState("");
  const [copied, setCopied] = useState(false);

  const diffPayload: DiffTracesPayload | null = (() => {
    if (evidence?.kind !== "diff_traces") return null;
    if (evidence.payload && typeof evidence.payload === "object") {
      const p = evidence.payload as unknown as Partial<DiffTracesPayload>;
      return {
        equivalent: p.equivalent ?? (p.divergences?.length ?? 0) === 0,
        compared_ports: p.compared_ports ?? 0,
        t_div: p.t_div ?? null,
        divergences: Array.isArray(p.divergences) ? p.divergences : [],
        x_guard_violations: Array.isArray(p.x_guard_violations) ? p.x_guard_violations : [],
        local_causal_cone: Array.isArray(p.local_causal_cone) ? p.local_causal_cone : [],
      };
    }
    const raw = evidence as unknown as {
      first_divergence_time?: number;
      diffs?: { path?: string; time?: number; lhs?: string; rhs?: string; classification?: string }[];
    };
    const diffs = Array.isArray(raw.diffs) ? raw.diffs : [];
    return {
      equivalent: diffs.length === 0,
      compared_ports: diffs.length,
      t_div: raw.first_divergence_time ?? (diffs[0]?.time ?? null),
      divergences: diffs.map((d) => ({
        time: d.time ?? 0,
        ref_signal: d.path ?? "",
        dut_signal: d.path ?? "",
        ref_value: d.lhs ?? "",
        dut_value: d.rhs ?? "",
      })),
      x_guard_violations: [],
      local_causal_cone: [],
    };
  })();

  const prettyJson = evidence ? JSON.stringify(evidence, null, 2) : "";

  return (
    <div className="pane-column" data-testid="evidence-console">
      <div className="subtabs">
        <button
          type="button"
          className={`subtab ${tab === "evidence" ? "on" : ""}`}
          onClick={() => setTab("evidence")}
        >
          svpp.evidence/1
        </button>
        <button
          type="button"
          className={`subtab ${tab === "diff" ? "on" : ""}`}
          onClick={() => setTab("diff")}
        >
          Diff Traces
          {diffPayload && !diffPayload.equivalent && (
            <span className="status-pill pill-error mono" style={{ marginLeft: 5 }}>
              T_div={diffPayload.t_div ?? "?"}
            </span>
          )}
        </button>
        <button
          type="button"
          className={`subtab ${tab === "console" ? "on" : ""}`}
          onClick={() => setTab("console")}
        >
          Console ({consoleEntries.length})
        </button>
        <span className="spacer" />
        {tab === "evidence" && evidence && (
          <>
            <span className="muted small mono">
              {evidence.kind}
              {evidence.token_estimate != null
                ? ` · ~${evidence.token_estimate}/${evidence.max_tokens ?? 1024} tok`
                : ""}
            </span>
            <button
              type="button"
              className="btn small"
              onClick={() => {
                navigator.clipboard?.writeText(prettyJson).then(() => {
                  setCopied(true);
                  setTimeout(() => setCopied(false), 1500);
                }).catch(() => {});
              }}
            >
              {copied ? "Copied" : "Copy JSON"}
            </button>
          </>
        )}
      </div>

      <div className="pane-body">
        {tab === "evidence" && (
          evidence ? (
            <pre className="evidence-json mono">{prettyJson}</pre>
          ) : (
            <p className="empty small">
              No <code>svpp.evidence/1</code> packet yet. Trigger <strong>Cone</strong>, <strong>X?</strong>, or <strong>Diff Traces</strong>.
            </p>
          )
        )}

        {tab === "diff" && (
          <div className="diff-pane">
            <form
              className="diff-form"
              onSubmit={(e) => {
                e.preventDefault();
                if (!refPath.trim()) return;
                onRunDiff(refPath.trim(), dutPath.trim() || undefined, clockSig.trim() || undefined);
              }}
            >
              <input
                className="tool-input mono small"
                placeholder="Reference trace (.vcd/.fst/.sv)…"
                aria-label="Reference trace path"
                value={refPath}
                onChange={(e) => setRefPath(e.target.value)}
              />
              <input
                className="tool-input mono small"
                placeholder="DUT trace (blank = active workspace)"
                aria-label="DUT trace path"
                value={dutPath}
                onChange={(e) => setDutPath(e.target.value)}
              />
              <input
                className="tool-input mono small"
                style={{ maxWidth: 140 }}
                placeholder="Clock (optional)"
                aria-label="Clock signal"
                value={clockSig}
                onChange={(e) => setClockSig(e.target.value)}
              />
              <button type="submit" className="btn small active" disabled={!refPath.trim()}>
                Run Diff
              </button>
            </form>

            {diffPayload ? (
              <div className="diff-results">
                <div className="diff-summary small mono">
                  <span>
                    Status:{" "}
                    <strong className={diffPayload.equivalent ? "val-one" : "val-x"}>
                      {diffPayload.equivalent ? "EQUIVALENT" : "DIVERGED"}
                    </strong>
                  </span>
                  <span>Ports compared: {diffPayload.compared_ports}</span>
                  {diffPayload.t_div !== null && (
                    <button
                      type="button"
                      className="link mono small"
                      onClick={() => onJumpTime(diffPayload.t_div ?? 0)}
                    >
                      Jump to T_div={diffPayload.t_div}
                    </button>
                  )}
                </div>

                {diffPayload.divergences.length > 0 && (
                  <table className="apps-table mono">
                    <thead>
                      <tr>
                        <th>Time</th>
                        <th>Ref Signal</th>
                        <th>DUT Signal</th>
                        <th>Ref Value</th>
                        <th>DUT Value</th>
                      </tr>
                    </thead>
                    <tbody>
                      {diffPayload.divergences.map((d, i) => (
                        <tr key={i} onClick={() => onJumpTime(d.time)} style={{ cursor: "pointer" }}>
                          <td>{d.time}</td>
                          <td>{d.ref_signal}</td>
                          <td>{d.dut_signal}</td>
                          <td className="val-one">{d.ref_value}</td>
                          <td className="val-x">{d.dut_value}</td>
                        </tr>
                      ))}
                    </tbody>
                  </table>
                )}

                {diffPayload.x_guard_violations.length > 0 && (
                  <div className="xguard-box small">
                    <strong className="val-x">
                      SV→SC 2-State X-Guard Violations ({diffPayload.x_guard_violations.length})
                    </strong>
                    {diffPayload.x_guard_violations.map((v, i) => (
                      <div key={i} className="mono">
                        t={v.time}: {v.dut_signal} = {v.dut_value} (ref {v.ref_signal})
                      </div>
                    ))}
                  </div>
                )}
              </div>
            ) : (
              <p className="empty small">
                Compare a SystemC / golden reference trace against the active RTL workspace via Seam 5 (<code>diff_traces</code>).
              </p>
            )}
          </div>
        )}

        {tab === "console" && (
          <div className="console-list mono small">
            {simStdout.trim() && (
              <div className="console-stdout">
                <div className="muted">Simulation $display / $strobe stdout:</div>
                <pre>{simStdout}</pre>
              </div>
            )}
            {consoleEntries.map((entry, idx) => (
              <div key={idx} className={`console-row src-${entry.source}`}>
                <span className="console-tag">[{entry.source}]</span>
                <span className="strong">{entry.headline}</span>
                {entry.detail && <pre className="console-detail muted">{entry.detail}</pre>}
              </div>
            ))}
          </div>
        )}
      </div>
    </div>
  );
}
