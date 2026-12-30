// Silicon Slate — Debug Story Strip:
// Compact causal narrative strip sitting directly above the workbench:
//   [Focus Mode] › [Design / Failing SVA] › [Selected Signal @ C1 (4-state)] › [Active Source file:line] › [Causal Evidence / What-If]
// Clicking any hop jumps straight to the corresponding workbench view.

import { formatCompactTime } from "@silicon/workbench-kit";
import type { FocusMode, WorkspaceSummary } from "../types";

const FOCUS_LABELS: Record<FocusMode, string> = {
  debug: "Debug Wave",
  uvm: "UVM & RAL",
  signoff: "Signoff",
  whatif: "What-If & Replay",
};

function baseName(p: string | null): string | null {
  if (!p) return null;
  const parts = p.split(/[\\/]/);
  return parts[parts.length - 1] || p;
}

/**
 * Compact causal narrative strip showing active focus mode, design/assertion status,
 * selected signal value at C1, active source location, and evidence jump chips.
 */
export function DebugStoryStrip({
  workspace,
  focusMode,
  selectedSignal,
  sourcePath,
  sourceLine,
  assertionFailCount,
  activeForceCount,
  onJumpWave,
  onJumpSource,
  onJumpCone,
  onJumpAssertions,
  onOpenWhatIf,
}: {
  workspace: WorkspaceSummary | null;
  focusMode: FocusMode;
  selectedSignal: string | null;
  sourcePath: string | null;
  sourceLine: number;
  assertionFailCount: number;
  activeForceCount: number;
  onJumpWave: () => void;
  onJumpSource: () => void;
  onJumpCone: () => void;
  onJumpAssertions: () => void;
  onOpenWhatIf: () => void;
}) {
  if (!workspace) return null;

  const vp = workspace.ui_state.viewport;
  const cursor = vp.cursor_primary;
  const allSigs = (workspace.scopes ?? []).flatMap((sc) => sc.signals);
  const sigInfo = selectedSignal ? allSigs.find((s) => s.path === selectedSignal) ?? null : null;
  const srcName = baseName(sourcePath);
  const evidence = workspace.last_evidence;
  const evidenceLabel = evidence
    ? evidence.x_origin_signal
      ? `X-Origin: ${evidence.x_origin_signal}${evidence.x_origin_time != null ? ` @t=${evidence.x_origin_time}` : ""}`
      : evidence.summary
        ? evidence.summary.slice(0, 48)
        : evidence.kind
    : null;

  return (
    <div
      className="debug-story-strip"
      data-testid="debug-story-strip"
      role="region"
      aria-label="Debug story summary"
    >
      <span className="story-mode-badge mono" data-testid="story-focus-mode">
        {FOCUS_LABELS[focusMode]}
      </span>

      <span className="story-sep" aria-hidden="true">›</span>

      <button
        type="button"
        className="story-hop"
        onClick={onJumpWave}
        title="Focus waveform view"
      >
        <span className="story-hop-label">{workspace.title}</span>
        {cursor != null && (
          <span className="story-chip mono swk-num" title={formatCompactTime(cursor, "ns")}>
            @t={cursor}
          </span>
        )}
      </button>

      {assertionFailCount > 0 && (
        <>
          <span className="story-sep" aria-hidden="true">›</span>
          <button
            type="button"
            className="story-hop story-hop-err"
            data-testid="story-sva-fail"
            onClick={onJumpAssertions}
            title="Jump to failing SVA assertions"
          >
            <span className="story-dot err" aria-hidden="true" />
            <span>{assertionFailCount} SVA fail{assertionFailCount === 1 ? "" : "s"}</span>
          </button>
        </>
      )}

      {selectedSignal && (
        <>
          <span className="story-sep" aria-hidden="true">›</span>
          <button
            type="button"
            className="story-hop"
            data-testid="story-selected-signal"
            onClick={onJumpWave}
            title={`Selected signal: ${selectedSignal}`}
          >
            <span className="mono strong">{selectedSignal}</span>
            {sigInfo && (
              <span
                className={`story-val mono ${sigInfo.has_x ? "val-x" : sigInfo.has_z ? "val-z" : ""}`}
              >
                {sigInfo.value_at_c1}
              </span>
            )}
          </button>
        </>
      )}

      {srcName && (
        <>
          <span className="story-sep" aria-hidden="true">›</span>
          <button
            type="button"
            className="story-hop"
            data-testid="story-source-hop"
            onClick={onJumpSource}
            title={`Jump to ${sourcePath}:${sourceLine}`}
          >
            <span className="mono">{srcName}:{sourceLine}</span>
          </button>
        </>
      )}

      {evidenceLabel && (
        <>
          <span className="story-sep" aria-hidden="true">›</span>
          <button
            type="button"
            className="story-hop story-hop-accent"
            data-testid="story-evidence-hop"
            onClick={onJumpCone}
            title="Inspect causal cone and evidence"
          >
            <span className="ellipsis">{evidenceLabel}</span>
          </button>
        </>
      )}

      <span className="spacer" />

      {activeForceCount > 0 && (
        <span className="story-chip story-chip-warn mono" title="Active live simulator forces">
          {activeForceCount} force{activeForceCount === 1 ? "" : "s"}
        </span>
      )}

      {workspace.sim_control.available && (
        <button
          type="button"
          className="story-action"
          data-testid="story-whatif-btn"
          onClick={onOpenWhatIf}
          title="Open What-If counterfactual force probe (W)"
        >
          What-If Probe
        </button>
      )}
    </div>
  );
}
