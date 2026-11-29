// =============================================================================
// apps/svpp-studio/scripts/e2e/layout_audit.mjs
// Layer 2 Responsive Layout, Button-Collision, Clipping & DnD Dropzone Auditor
// =============================================================================
// Catches:
//  - Overlapping interactive controls (e.g., Copilot narrow-pane header/composer)
//  - Clipped toolbar/header pills (e.g., RTL Source bar, 1024px MenuBar)
//  - Stuck/orphaned Dockview DnD gray dropzone overlays after drag/cancel
//  - Theme-dependent layout regressions across Light, Dark, and Hi-Con
// =============================================================================

import { sleep } from "./cdp_client.mjs";

export const AUDIT_THEMES = [
  { id: "graphite-mono-light", label: "Graphite Light" },
  { id: "graphite-mono-dark", label: "Graphite Dark" },
  { id: "high-contrast", label: "Hi-Con" },
];

export const AUDIT_VIEWPORTS = [
  { name: "compact-1024x680", width: 1024, height: 680 },
  { name: "desktop-1440x900", width: 1440, height: 900 },
  { name: "wide-1920x1080", width: 1920, height: 1080 },
];

export const NARROW_PANE_WIDTHS = [220, 280, 360];

export const DROPZONE_SELECTORS = [
  ".dv-drop-target-dropzone",
  ".dv-drop-target-selection",
  ".dv-drop-target-anchor",
  ".dv-dnd-compass",
  '[data-testid="trace-drop-indicator"]',
];

// -----------------------------------------------------------------------------
// Pure Geometry & Classification Helpers (unit-tested directly via node --test)
// -----------------------------------------------------------------------------

export function computeOverlapRect(a, b) {
  const left = Math.max(a.left, b.left);
  const top = Math.max(a.top, b.top);
  const right = Math.min(a.right, b.right);
  const bottom = Math.min(a.bottom, b.bottom);
  const width = Math.max(0, right - left);
  const height = Math.max(0, bottom - top);
  return { left, top, right, bottom, width, height, area: width * height };
}

export function computeOverlapArea(a, b) {
  return computeOverlapRect(a, b).area;
}

/**
 * Checks a list of visible interactive controls inside a container for:
 *  1) Pairwise bounding-box collisions (`overlapArea > maxOverlapPx2`) between
 *     non-ancestor/non-descendant controls.
 *  2) Horizontal or vertical clipping outside `containerRect` beyond `clipTolerancePx`.
 *
 * Each control entry:
 *   { id, label, rect: { left, top, right, bottom, width, height },
 *     ancestorIndices?: number[], allowVerticalClip?: boolean, allowHorizontalClip?: boolean }
 */
export function findControlCollisions(controls, containerRect, opts = {}) {
  const {
    maxOverlapPx2 = 2.0,
    clipTolerancePx = 2.0,
    checkHorizontalClip = true,
    checkVerticalClip = false,
  } = opts;

  const overlaps = [];
  const clipped = [];

  for (let i = 0; i < controls.length; ++i) {
    const a = controls[i];
    if (!a?.rect || a.rect.width <= 0.5 || a.rect.height <= 0.5) continue;

    if (containerRect) {
      const horizClip =
        checkHorizontalClip &&
        !a.allowHorizontalClip &&
        (a.rect.left < containerRect.left - clipTolerancePx ||
          a.rect.right > containerRect.right + clipTolerancePx);
      const vertClip =
        checkVerticalClip &&
        !a.allowVerticalClip &&
        (a.rect.top < containerRect.top - clipTolerancePx ||
          a.rect.bottom > containerRect.bottom + clipTolerancePx);

      if (horizClip || vertClip) {
        clipped.push({
          control: a.label || a.id || `ctrl#${i}`,
          rect: roundRect(a.rect),
          container: roundRect(containerRect),
          overflowLeftPx: Math.max(0, Math.round((containerRect.left - a.rect.left) * 10) / 10),
          overflowRightPx: Math.max(0, Math.round((a.rect.right - containerRect.right) * 10) / 10),
          overflowTopPx: Math.max(0, Math.round((containerRect.top - a.rect.top) * 10) / 10),
          overflowBottomPx: Math.max(0, Math.round((a.rect.bottom - containerRect.bottom) * 10) / 10),
        });
      }
    }

    for (let j = i + 1; j < controls.length; ++j) {
      const b = controls[j];
      if (!b?.rect || b.rect.width <= 0.5 || b.rect.height <= 0.5) continue;

      // Skip intentional DOM nesting (e.g., an inline clear button inside a wrapper role="button")
      const aAnc = a.ancestorIndices ?? [];
      const bAnc = b.ancestorIndices ?? [];
      if (aAnc.includes(j) || bAnc.includes(i)) continue;

      const ov = computeOverlapRect(a.rect, b.rect);
      if (ov.area > maxOverlapPx2) {
        overlaps.push({
          a: a.label || a.id || `ctrl#${i}`,
          b: b.label || b.id || `ctrl#${j}`,
          aRect: roundRect(a.rect),
          bRect: roundRect(b.rect),
          overlapPx2: Math.round(ov.area * 10) / 10,
          overlapBox: roundRect(ov),
        });
      }
    }
  }

  return {
    ok: overlaps.length === 0 && clipped.length === 0,
    checkedControls: controls.length,
    overlaps,
    clipped,
  };
}

export function isDropzoneOverlayVisible(rect, style = {}) {
  if (!rect) return false;
  const w = Number(rect.width) || 0;
  const h = Number(rect.height) || 0;
  if (w <= 1 || h <= 1) return false;
  if (style.display === "none" || style.visibility === "hidden") return false;
  const op = style.opacity !== undefined ? parseFloat(String(style.opacity)) : 1;
  if (Number.isFinite(op) && op <= 0.01) return false;
  return true;
}

export function roundRect(r) {
  return {
    left: Math.round((r.left ?? 0) * 10) / 10,
    top: Math.round((r.top ?? 0) * 10) / 10,
    right: Math.round((r.right ?? 0) * 10) / 10,
    bottom: Math.round((r.bottom ?? 0) * 10) / 10,
    width: Math.round((r.width ?? 0) * 10) / 10,
    height: Math.round((r.height ?? 0) * 10) / 10,
  };
}

export function summarizeCollisions(containerLabel, auditResult) {
  const parts = [];
  for (const ov of auditResult.overlaps) {
    parts.push(
      `OVERLAP(${ov.overlapPx2}px²): "${ov.a}" ${JSON.stringify(ov.aRect)} vs "${ov.b}" ${JSON.stringify(ov.bRect)}`,
    );
  }
  for (const cl of auditResult.clipped) {
    parts.push(
      `CLIPPED: "${cl.control}" ${JSON.stringify(cl.rect)} outside ${containerLabel} ${JSON.stringify(cl.container)} (R+${cl.overflowRightPx}px, L+${cl.overflowLeftPx}px)`,
    );
  }
  return parts.join(" | ");
}

// -----------------------------------------------------------------------------
// Live CDP Layout, Collision & Dropzone Audits
// -----------------------------------------------------------------------------

const INTERACTIVE_QUERY = [
  "button",
  'input:not([type="hidden"])',
  "select",
  "textarea",
  '[role="button"]',
  '[role="tab"]',
].join(", ");

/**
 * Inspects every visible interactive control inside `containerSelector` and
 * fails with exact element names + bounding rects if ANY two sibling interactive
 * controls overlap (> 2px²) or clip horizontally outside their container.
 */
export async function assertNoButtonCollisions(cdp, containerSelector, opts = {}) {
  const {
    label = containerSelector,
    maxOverlapPx2 = 2.0,
    clipTolerancePx = 2.5,
    checkHorizontalClip = true,
    checkVerticalClip = false,
    allowMissing = false,
    checkHorizontalScrollOverflow = false,
  } = opts;

  const snapshot = await cdp.evalJs(`
    const container = document.querySelector(${JSON.stringify(containerSelector)});
    if (!container) return { found: false };
    const ccs = getComputedStyle(container);
    const cr = container.getBoundingClientRect();
    if (cr.width <= 1 || cr.height <= 1 || ccs.display === "none" || ccs.visibility === "hidden") {
      return { found: false, hidden: true };
    }
    const raw = Array.from(container.querySelectorAll(${JSON.stringify(INTERACTIVE_QUERY)}));
    const visibleEls = [];
    for (const el of raw) {
      const cs = getComputedStyle(el);
      if (cs.display === "none" || cs.visibility === "hidden" || parseFloat(cs.opacity || "1") <= 0.05) continue;
      const r = el.getBoundingClientRect();
      if (r.width <= 1 || r.height <= 1) continue;
      // Ignore items scrolled completely out of a scrollable vertical list
      if (r.bottom < cr.top - 2 || r.top > cr.bottom + 2) continue;
      visibleEls.push(el);
    }

    const controls = visibleEls.map((el, idx) => {
      const r = el.getBoundingClientRect();
      const ancestorIndices = [];
      for (let j = 0; j < visibleEls.length; ++j) {
        if (j !== idx && visibleEls[j].contains(el)) {
          ancestorIndices.push(j);
        }
      }
      const tid = el.getAttribute("data-testid");
      const aria = el.getAttribute("aria-label");
      const txt = (el.textContent || "").trim().replace(/\\s+/g, " ").slice(0, 40);
      const tag = el.tagName.toLowerCase();
      const label = tid ? \`[\${tid}]\` : aria ? \`\${tag}("\${aria}")\` : txt ? \`\${tag}("\${txt}")\` : \`\${tag}.\${String(el.className || "").split(" ")[0] || idx}\`;
      // Check if an ancestor inside container explicitly allows horizontal scroll
      let p = el.parentElement;
      let inHorizScroller = false;
      while (p && p !== container) {
        const pcs = getComputedStyle(p);
        if (pcs.overflowX === "auto" || pcs.overflowX === "scroll") {
          inHorizScroller = true;
          break;
        }
        p = p.parentElement;
      }
      return {
        id: tid || \`ctrl-\${idx}\`,
        label,
        rect: { left: r.left, top: r.top, right: r.right, bottom: r.bottom, width: r.width, height: r.height },
        ancestorIndices,
        allowHorizontalClip: inHorizScroller,
      };
    });

    return {
      found: true,
      containerRect: { left: cr.left, top: cr.top, right: cr.right, bottom: cr.bottom, width: cr.width, height: cr.height },
      scrollWidth: container.scrollWidth,
      clientWidth: container.clientWidth,
      overflowX: ccs.overflowX,
      controls,
    };
  `);

  if (!snapshot.found) {
    if (allowMissing) {
      return { ok: true, skipped: true, checkedControls: 0, overlaps: [], clipped: [] };
    }
    throw new Error(`Layout audit container missing or hidden: ${containerSelector}`);
  }

  const result = findControlCollisions(snapshot.controls, snapshot.containerRect, {
    maxOverlapPx2,
    clipTolerancePx,
    checkHorizontalClip,
    checkVerticalClip,
  });

  const horizOverflowPx = Math.max(0, snapshot.scrollWidth - snapshot.clientWidth);
  const badScrollOverflow =
    checkHorizontalScrollOverflow &&
    snapshot.overflowX !== "auto" &&
    snapshot.overflowX !== "scroll" &&
    horizOverflowPx > clipTolerancePx + 2;

  if (!result.ok || badScrollOverflow) {
    const details = summarizeCollisions(label, result);
    const scrollMsg = badScrollOverflow
      ? `HORIZONTAL_OVERFLOW: scrollWidth=${snapshot.scrollWidth} > clientWidth=${snapshot.clientWidth} (+${horizOverflowPx}px)`
      : "";
    throw new Error(
      `LAYOUT COLLISION/CLIP in ${label} (${Math.round(snapshot.containerRect.width)}x${Math.round(snapshot.containerRect.height)}): ${[details, scrollMsg].filter(Boolean).join(" | ")}`,
    );
  }

  return {
    ...result,
    width: Math.round(snapshot.containerRect.width),
    height: Math.round(snapshot.containerRect.height),
  };
}

/**
 * Verifies ZERO visible Dockview dropzone overlays (`.dv-drop-target-dropzone`,
 * `.dv-drop-target-selection`, `.dv-drop-target-anchor`) or stuck trace drop
 * indicators remain in the DOM after any drag/drop or cancel.
 */
export async function assertNoOrphanedDropzones(cdp, contextLabel = "workspace") {
  const found = await cdp.evalJs(`
    const selectors = ${JSON.stringify(DROPZONE_SELECTORS)};
    const stuck = [];
    for (const sel of selectors) {
      for (const el of document.querySelectorAll(sel)) {
        const r = el.getBoundingClientRect();
        const cs = getComputedStyle(el);
        const op = parseFloat(cs.opacity || "1");
        if (r.width > 1 && r.height > 1 && cs.display !== "none" && cs.visibility !== "hidden" && op > 0.01) {
          stuck.push({
            selector: sel,
            className: String(el.className || "").slice(0, 120),
            rect: { left: Math.round(r.left), top: Math.round(r.top), width: Math.round(r.width), height: Math.round(r.height) },
            opacity: op,
            bg: cs.backgroundColor,
          });
        }
      }
    }
    return stuck;
  `);

  if (found.length > 0) {
    throw new Error(
      `ORPHANED DND DROPZONE OVERLAY(S) detected (${contextLabel}): ${JSON.stringify(found)}`,
    );
  }
  return { ok: true, count: 0 };
}

/**
 * Resizes a Dockview pane horizontally toward `targetWidth` by dragging the
 * nearest vertical splitview sash (`.dv-sash`) with real pointer events.
 */
export async function resizeDockviewPaneToWidth(cdp, paneSelector, targetWidth) {
  const probe = await cdp.evalJs(`
    const pane = document.querySelector(${JSON.stringify(paneSelector)});
    if (!pane) return null;
    const pr = pane.getBoundingClientRect();
    if (pr.width <= 1) return null;
    // Find closest vertical Dockview sash near either left or right edge of this pane
    const sashes = Array.from(document.querySelectorAll(".dv-sash")).filter((s) => {
      const r = s.getBoundingClientRect();
      const cs = getComputedStyle(s);
      // Vertical divider sash is tall and narrow
      return r.height > 60 && r.width <= 24 && cs.display !== "none" && cs.visibility !== "hidden";
    });
    let best = null;
    for (const s of sashes) {
      const sr = s.getBoundingClientRect();
      // Must vertically overlap the pane
      const vOverlap = Math.min(pr.bottom, sr.bottom) - Math.max(pr.top, sr.top);
      if (vOverlap < 30) continue;
      const distLeft = Math.abs(sr.left + sr.width / 2 - pr.left);
      const distRight = Math.abs(sr.left + sr.width / 2 - pr.right);
      const side = distLeft <= distRight ? "left" : "right";
      const dist = Math.min(distLeft, distRight);
      if (dist <= 36 && (!best || dist < best.dist)) {
        best = {
          side,
          dist,
          sashX: sr.left + sr.width / 2,
          sashY: Math.max(pr.top, sr.top) + vOverlap / 2,
          paneWidth: pr.width,
        };
      }
    }
    return best ? { ...best, paneRect: { left: pr.left, top: pr.top, width: pr.width, height: pr.height } } : { noSash: true, paneWidth: pr.width };
  `);

  if (!probe || probe.noSash) {
    return {
      resized: false,
      beforeWidth: probe ? Math.round(probe.paneWidth) : 0,
      afterWidth: probe ? Math.round(probe.paneWidth) : 0,
    };
  }

  const deltaNeeded = probe.paneWidth - targetWidth;
  if (Math.abs(deltaNeeded) < 6) {
    return {
      resized: false,
      beforeWidth: Math.round(probe.paneWidth),
      afterWidth: Math.round(probe.paneWidth),
    };
  }

  // If sash is on the left edge (e.g. Copilot on the right side), dragging sash RIGHT narrows pane.
  // If sash is on the right edge (e.g. Explorer on the left side), dragging sash LEFT narrows pane.
  const dx = probe.side === "left" ? deltaNeeded : -deltaNeeded;
  const from = { x: probe.sashX, y: probe.sashY };
  const to = {
    x: Math.max(20, Math.min(cdp.viewport.width - 20, probe.sashX + dx)),
    y: probe.sashY,
  };

  await cdp.realDrag(from, to, { steps: 10, stepDelayMs: 14, settleMs: 140 });

  const afterWidth = await cdp.evalJs(`
    const pane = document.querySelector(${JSON.stringify(paneSelector)});
    return pane ? Math.round(pane.getBoundingClientRect().width) : 0;
  `);

  return {
    resized: true,
    side: probe.side,
    beforeWidth: Math.round(probe.paneWidth),
    afterWidth,
  };
}

/**
 * Full Layer 2 Theme x Viewport x Narrow-Pane Collision & Clipping Sweep.
 * Sweeps Light, Dark, and Hi-Con themes across 1024x680, 1440x900, and 1920x1080,
 * plus resizes Dockview sashes to audit Copilot, RTL Source, Explorer, Waveform,
 * and Evidence panes at narrow widths (~220px-280px).
 */
export async function runThemeAndViewportSweep(cdp, opts = {}) {
  const {
    themes = AUDIT_THEMES,
    viewports = AUDIT_VIEWPORTS,
    narrowTargets = [
      {
        name: "Copilot",
        selectors: ['[data-testid="proposals-copilot"]', '[data-testid="copilot-pane"]', ".copilot-pane"],
        subBars: [".copilot-header", ".composer-toolbar"],
        widths: [220, 280],
      },
      {
        name: "RTL Source",
        selectors: ['[data-testid="source-view"]', ".source-wrap"],
        subBars: [".source-bar"],
        widths: [240, 280],
      },
      {
        name: "Design Explorer",
        selectors: ['[data-testid="design-tree"]'],
        subBars: [".pane-bar"],
        widths: [220, 260],
      },
    ],
    continueOnFailure = false,
  } = opts;

  const failures = [];
  const checks = [];

  const record = async (name, fn) => {
    try {
      const detail = await fn();
      checks.push({ name, ok: true, detail });
    } catch (err) {
      checks.push({ name, ok: false, error: err.message });
      failures.push({ name, error: err.message });
      if (!continueOnFailure) throw err;
    }
  };

  const resolveFirstVisible = async (selectors) => {
    return cdp.evalJs(`
      for (const s of ${JSON.stringify(selectors)}) {
        const el = document.querySelector(s);
        if (el) {
          const r = el.getBoundingClientRect();
          if (r.width > 10 && r.height > 10) return s;
        }
      }
      return null;
    `);
  };

  try {
    for (const theme of themes) {
      await cdp.selectOption('[data-testid="theme-switcher"]', theme.id);
      await cdp.waitForCondition(
        `theme applied: ${theme.id}`,
        `return document.documentElement.dataset.theme === ${JSON.stringify(theme.id)};`,
        4000,
      );

      for (const vp of viewports) {
        await cdp.setViewport(vp.width, vp.height, 2);

        // 1. Unified top MenuBar + ContextBar collision & clipping check
        await record(`${theme.label} @ ${vp.name} — Top MenuBar/Toolbar`, () =>
          assertNoButtonCollisions(cdp, '[data-testid="unified-top-toolbar"]', {
            label: `TopToolbar[${theme.label}@${vp.name}]`,
            checkHorizontalClip: true,
          }),
        );

        // 2. Visible workspace panes collision check
        const paneAuditList = [
          { label: "DesignExplorer", sel: '[data-testid="design-tree"]' },
          { label: "Waveform", sel: '[data-testid="trace-view"]' },
          { label: "RTLSource", sel: '[data-testid="source-view"]' },
          { label: "Copilot", sel: ".copilot-pane" },
          { label: "EvidenceConsole", sel: '[data-testid="evidence-console"]' },
        ];
        for (const p of paneAuditList) {
          await record(`${theme.label} @ ${vp.name} — ${p.label}`, () =>
            assertNoButtonCollisions(cdp, p.sel, {
              label: `${p.label}[${theme.label}@${vp.name}]`,
              allowMissing: true,
              checkHorizontalClip: true,
            }),
          );
        }

        // 3. Ensure zero orphaned dropzones across viewport resizes
        await record(`${theme.label} @ ${vp.name} — No Orphaned Dropzones`, () =>
          assertNoOrphanedDropzones(cdp, `${theme.label}@${vp.name}`),
        );
      }

      // 4. Narrow-pane Dockview sash resize sweep at standard 1440x900 desktop
      await cdp.setViewport(1440, 900, 2);
      for (const target of narrowTargets) {
        let toggledRightForAudit = false;
        let paneSel = await resolveFirstVisible(target.selectors);
        if (!paneSel && target.name === "Copilot") {
          await cdp.realClick('[data-testid="tb-toggle-right"]');
          await cdp.waitForSelector('[data-testid="proposals-copilot"]', 4000);
          toggledRightForAudit = true;
          paneSel = await resolveFirstVisible(target.selectors);
        }
        if (!paneSel) continue;

        const origWidth = await cdp.evalJs(
          `return Math.round(document.querySelector(${JSON.stringify(paneSel)})?.getBoundingClientRect().width ?? 0);`,
        );

        for (const targetW of target.widths) {
          const resizeRes = await resizeDockviewPaneToWidth(cdp, paneSel, targetW);
          await record(
            `${theme.label} narrow-pane ${target.name} (~${resizeRes.afterWidth}px target ${targetW}px)`,
            async () => {
              const res = await assertNoButtonCollisions(cdp, paneSel, {
                label: `${target.name}@${resizeRes.afterWidth}px[${theme.label}]`,
                checkHorizontalClip: true,
              });
              for (const barSel of target.subBars ?? []) {
                const scoped = `${paneSel} ${barSel}`;
                await assertNoButtonCollisions(cdp, scoped, {
                  label: `${target.name}${barSel}@${resizeRes.afterWidth}px[${theme.label}]`,
                  allowMissing: true,
                  checkHorizontalClip: true,
                });
              }
              return { ...res, requestedWidth: targetW, achievedWidth: resizeRes.afterWidth };
            },
          );
        }

        // Restore original pane width before next target
        if (origWidth > 0) {
          await resizeDockviewPaneToWidth(cdp, paneSel, origWidth);
        }
        if (toggledRightForAudit) {
          await cdp.realClick('[data-testid="tb-toggle-right"]');
          await cdp.waitForCondition(
            "svAgent closed after narrow audit",
            `return !document.querySelector('[data-testid="proposals-copilot"]');`,
            4000,
          );
        }
      }
    }
  } finally {
    // Restore canonical Graphite Mono Light @ 1440x900 after sweep
    try {
      await cdp.selectOption('[data-testid="theme-switcher"]', "graphite-mono-light");
      await cdp.setViewport(1440, 900, 2);
    } catch {
      // ignore teardown errors
    }
  }

  return {
    ok: failures.length === 0,
    totalChecks: checks.length,
    passedChecks: checks.filter((c) => c.ok).length,
    failures,
    checks,
  };
}
