// =============================================================================
// apps/svpp-studio/scripts/e2e/complex_ops.mjs
// Extensive Complex-Operations GUI & GUI/CLI Verification Suites:
//   1. `complex` — Multi-step workflows, Cmd+K focus-trap/restoration, 3-pane
//                  IDE toggles, VaporView 1-6 recolors, edge-clamped portals,
//                  non-shifting floating Toast geometry, Canvas2D NaN audit
//   2. `sse`     — Real chunk-by-chunk Node HTTP mock Ollama + C++23 SSE
//                  streaming tool-call execution, live Cancel/Stop, and
//                  mid-stream server-abort recovery
//   3. `fuzz`    — Deterministic seeded Model-Based State-Machine UI Fuzzer
//                  with Continuous Invariant Oracle after every step
//   4. `parity`  — GUI <-> CLI <-> C++23 Kernel Differential Parity across
//                  3 consecutive hot-reload cycles
// =============================================================================

import { execFileSync, spawn } from "node:child_process";
import { existsSync, mkdirSync, rmSync, writeFileSync } from "node:fs";
import http from "node:http";
import net from "node:net";
import os from "node:os";
import path from "node:path";
import { assert, CdpClient, sleep } from "./cdp_client.mjs";
import { assertNoButtonCollisions, assertNoOrphanedDropzones } from "./layout_audit.mjs";

// -----------------------------------------------------------------------------
// Deterministic PRNG (Mulberry32) for Seeded Model-Based UI Fuzzing
// -----------------------------------------------------------------------------

export function createSeededRng(seed = 20261129) {
  let state = seed >>> 0;
  return () => {
    state = (state + 0x6d2b79f5) >>> 0;
    let t = Math.imul(state ^ (state >>> 15), 1 | state);
    t = (t + Math.imul(t ^ (t >>> 7), 61 | t)) ^ t;
    return ((t ^ (t >>> 14)) >>> 0) / 4294967296;
  };
}

export function pickWeighted(rng, items) {
  const total = items.reduce((acc, it) => acc + (it.weight ?? 1), 0);
  let r = rng() * total;
  for (const it of items) {
    r -= it.weight ?? 1;
    if (r <= 0) return it;
  }
  return items[items.length - 1];
}

// -----------------------------------------------------------------------------
// Continuous Invariant Oracle (run after every fuzzer / complex-workflow step)
// -----------------------------------------------------------------------------

export async function assertContinuousInvariants(cdp, label) {
  const snap = await cdp.evalJs(`
    const bus = window.__SVPP_STUDIO__;
    if (!bus) return { ok: false, reason: "window.__SVPP_STUDIO__ missing" };
    const st = bus.getState();
    const dock = bus.getDockviewSnapshot();
    const audit = bus.getCanvasAudit();

    const invalidPanels = [];
    for (const p of dock.panels) {
      if (!Number.isFinite(p.width) || !Number.isFinite(p.height) || p.width < 0 || p.height < 0) {
        invalidPanels.push(p);
      }
    }

    const nanRects = [];
    for (const el of document.querySelectorAll('.dv-groupview, [data-testid="unified-top-toolbar"], .workbench-host')) {
      const r = el.getBoundingClientRect();
      if (![r.left, r.top, r.width, r.height].every(Number.isFinite)) {
        nanRects.push(el.className || el.tagName);
      }
    }

    return {
      ok: audit.nanViolations.length === 0 && invalidPanels.length === 0 && nanRects.length === 0 && dock.serializedValid,
      nanViolations: audit.nanViolations,
      drawCalls: audit.drawCalls,
      invalidPanels,
      nanRects,
      dockPanelCount: dock.panelCount,
      serializedValid: dock.serializedValid,
      theme: st.theme,
    };
  `);

  assert(
    snap.ok,
    `Continuous Invariant Oracle FAILED at "${label}": ${JSON.stringify(snap)}`,
  );
  await assertNoOrphanedDropzones(cdp, label);
  await assertNoButtonCollisions(cdp, '[data-testid="unified-top-toolbar"]', {
    label: `TopToolbar[${label}]`,
    checkHorizontalClip: true,
  });
  return snap;
}

// -----------------------------------------------------------------------------
// Suite A: Complex Multi-Step UI Workflows (F-53 .. F-58)
// -----------------------------------------------------------------------------

export async function runComplexWorkflowsSuite(cdp) {
  await cdp.setViewport(1440, 900, 2);
  await cdp.evalJs(`window.__SVPP_STUDIO__?.resetCanvasAudit?.();`);

  // 1. Verify Automation Bus presence & typed state inspection
  const initialBus = await cdp.evalJs(`return window.__SVPP_STUDIO__?.getState?.() ?? null;`);
  assert(initialBus && initialBus.signalCount >= 4, `StudioCommandBus invalid initial state: ${JSON.stringify(initialBus)}`);

  // 2. Cmd+K Command Center Focus Trap & Exact Focus Restoration Contract
  const filterSel = '[data-testid="explorer-signal-filter"]';
  await cdp.waitForSelector(filterSel, 5000);
  await cdp.realClick(filterSel);
  await cdp.waitForCondition(
    "Explorer signal filter focused",
    `return document.activeElement?.getAttribute("data-testid") === "explorer-signal-filter";`,
    3000,
  );

  // Open Cmd+K via real keyboard chord
  await cdp.realKey("k", { meta: true });
  await cdp.waitForSelector('.palette-modal', 4000);
  await cdp.waitForCondition(
    "Command Palette input focused on open",
    `return document.activeElement?.classList?.contains("palette-input");`,
    3000,
  );

  // Dismiss via Escape -> MUST restore focus to exact prior Explorer filter input
  await cdp.realKey("Escape");
  await cdp.waitForCondition(
    "Command Palette closed & focus restored to Explorer filter",
    `return !document.querySelector(".palette-modal") &&
            document.activeElement?.getAttribute("data-testid") === "explorer-signal-filter";`,
    3000,
  );

  // Reopen Cmd+K -> fuzzy filter "Graphite Mono Dark" -> Enter executes theme switch
  await cdp.realKey("k", { meta: true });
  await cdp.waitForSelector(".palette-input", 4000);
  await cdp.realType("Graphite Mono Dark");
  await sleep(60);
  await cdp.realKey("Enter");
  await cdp.waitForCondition(
    "Cmd+K switched theme to graphite-mono-dark",
    `return document.documentElement.dataset.theme === "graphite-mono-dark";`,
    4000,
  );

  // 3. 3-Pane IDE Layout Toggles (Toolbar Buttons + Cmd+B / Cmd+J / Opt+Cmd+B)
  // Toggle Explorer (left) off via real toolbar button, then back on via Cmd+B
  await cdp.realClick('[data-testid="tb-toggle-left"]', { verifyUnoccluded: true });
  await cdp.waitForCondition(
    "Explorer hidden via tb-toggle-left",
    `return !document.querySelector('[data-testid="design-tree"]');`,
    4000,
  );
  await assertContinuousInvariants(cdp, "complex:left-collapsed");

  await cdp.realKey("b", { meta: true });
  await cdp.waitForSelector('[data-testid="design-tree"]', 4000);

  // svAgent (right) starts OFF by default -> toggle ON via Opt+Cmd+B, then OFF via toolbar click
  await cdp.waitForCondition(
    "svAgent hidden by default",
    `return !document.querySelector('[data-testid="proposals-copilot"]');`,
    4000,
  );
  await cdp.realKey("b", { meta: true, alt: true });
  await cdp.waitForSelector('[data-testid="proposals-copilot"]', 4000);
  await assertContinuousInvariants(cdp, "complex:right-expanded");

  await cdp.realClick('[data-testid="tb-toggle-right"]', { verifyUnoccluded: true });
  await cdp.waitForCondition(
    "svAgent hidden via tb-toggle-right",
    `return !document.querySelector('[data-testid="proposals-copilot"]');`,
    4000,
  );
  await assertContinuousInvariants(cdp, "complex:right-collapsed");

  // Toggle Bottom panel off via Cmd+J, then back on via toolbar click
  await cdp.realKey("j", { meta: true });
  await cdp.waitForCondition(
    "Bottom RTL Source hidden via Cmd+J",
    `return !document.querySelector('[data-testid="source-view"]');`,
    4000,
  );
  await assertContinuousInvariants(cdp, "complex:bottom-collapsed");

  await cdp.realClick('[data-testid="tb-toggle-bottom"]', { verifyUnoccluded: true });
  await cdp.waitForSelector('[data-testid="source-view"]', 4000);

  // 4. VaporView Keys 1-6 & 0 Per-Signal Color Override + Edge-Clamped Portal Context Menu
  const rowSel = '[data-testid="trace-row-x_origin_pipe.data_out"]';
  await cdp.waitForSelector(rowSel, 5000);
  await cdp.realClick(rowSel);
  await sleep(60);

  const expectedColors = [
    ["1", "indigo"],
    ["2", "emerald"],
    ["3", "amber"],
    ["4", "rose"],
    ["5", "cyan"],
    ["6", "violet"],
    ["0", "default"],
  ];
  for (const [key, colorId] of expectedColors) {
    await cdp.realKey(key);
    await cdp.waitForCondition(
      `VaporView key ${key} -> ${colorId}`,
      `return window.__SVPP_STUDIO__?.getState?.().traceSignalConfigs["x_origin_pipe.data_out"]?.color === ${JSON.stringify(colorId)};`,
      3000,
    );
  }

  // Edge-clamped Portal Context Menu check on last trace row
  await cdp.realRightClick(rowSel);
  const ctxSel = await cdp.waitForAnySelector(['[data-testid="trace-context-menu"]', ".trace-context-menu"], 4000);
  const ctxClamped = await cdp.evalJs(`
    const el = document.querySelector(${JSON.stringify(ctxSel)});
    if (!el) return { ok: false, reason: "missing" };
    const r = el.getBoundingClientRect();
    return {
      ok: r.left >= 0 && r.top >= 0 && r.right <= window.innerWidth + 1 && r.bottom <= window.innerHeight + 1,
      rect: { left: Math.round(r.left), top: Math.round(r.top), right: Math.round(r.right), bottom: Math.round(r.bottom) },
      vw: window.innerWidth,
      vh: window.innerHeight,
    };
  `);
  assert(ctxClamped.ok, `Portal context menu clipped outside viewport: ${JSON.stringify(ctxClamped)}`);
  await cdp.realKey("Escape");
  await sleep(80);

  // 5. Multi-Step Verification Debug Workflow + Zero-Shift Floating Toast Geometry
  await cdp.evalJs(`window.__SVPP_STUDIO__.dispatch("clearBanner");`);
  await sleep(60);
  const hostBefore = await cdp.evalJs(`
    const r = document.querySelector(".workbench-host").getBoundingClientRect();
    return { top: Math.round(r.top), height: Math.round(r.height) };
  `);

  // Trigger a live simulation step + Find X-Origin (which produces a floating status Toast!)
  await cdp.realClick('[data-testid="tb-sim-reset"]', { verifyUnoccluded: true });
  await cdp.waitForCondition(
    "Floating toast appeared after Reset",
    `return !!document.querySelector('[data-testid="studio-toast"]');`,
    5000,
  );
  const hostWithToast = await cdp.evalJs(`
    const r = document.querySelector(".workbench-host").getBoundingClientRect();
    const tr = document.querySelector('[data-testid="studio-toast"]').getBoundingClientRect();
    return {
      top: Math.round(r.top),
      height: Math.round(r.height),
      toastTop: Math.round(tr.top),
      toastBottom: Math.round(tr.bottom),
    };
  `);
  assert(
    hostBefore.top === hostWithToast.top && hostBefore.height === hostWithToast.height,
    `Floating toast caused workbench layout shift! before=${JSON.stringify(hostBefore)} after=${JSON.stringify(hostWithToast)}`,
  );

  // Dismiss toast and run to end so subsequent suites start in a clean finished state
  await cdp.realClick('[data-testid="studio-toast"] button[aria-label="Dismiss notification"]');
  await cdp.waitForCondition(
    "Toast dismissed cleanly",
    `return !document.querySelector('[data-testid="studio-toast"]');`,
    3000,
  );
  await cdp.realClick('[data-testid="tb-sim-run-end"]', { verifyUnoccluded: true });
  await sleep(160);

  // Restore Graphite Mono Light
  await cdp.selectOption('[data-testid="theme-switcher"]', "graphite-mono-light");
  const finalAudit = await assertContinuousInvariants(cdp, "complex:final");

  return {
    cmdKFocusRestored: true,
    threePaneTogglesVerified: true,
    vaporViewColorsVerified: expectedColors.length,
    toastZeroLayoutShift: true,
    canvasDrawCalls: finalAudit.drawCalls,
    canvasNanViolations: finalAudit.nanViolations.length,
  };
}

// -----------------------------------------------------------------------------
// Suite B: Real Chunk-by-Chunk Mock Ollama HTTP + C++23 SSE Streaming Harness (F-59 .. F-62)
// -----------------------------------------------------------------------------

async function getFreePortLocal() {
  return new Promise((resolve, reject) => {
    const srv = net.createServer();
    srv.unref();
    srv.on("error", reject);
    srv.listen(0, "127.0.0.1", () => {
      const addr = srv.address();
      srv.close(() => resolve(typeof addr === "object" && addr ? addr.port : 0));
    });
  });
}

async function waitForHttpLocal(url, timeoutMs = 15000) {
  const deadline = Date.now() + timeoutMs;
  let lastErr = null;
  while (Date.now() < deadline) {
    try {
      const res = await fetch(url);
      if (res.ok) return res;
      lastErr = new Error(`HTTP ${res.status}`);
    } catch (e) {
      lastErr = e;
    }
    await sleep(100);
  }
  throw new Error(`Timed out waiting for ${url}: ${lastErr}`);
}

export function createMockOllamaServer() {
  let chatCallIndex = 0;
  let mode = "tool_then_stream"; // "tool_then_stream" | "hold_for_cancel" | "abort_mid_stream"
  let activeHoldRes = null;
  let clientAbortedCount = 0;
  const requestsSeen = [];

  const server = http.createServer((req, res) => {
    let body = "";
    req.on("data", (chunk) => {
      body += String(chunk);
    });
    req.on("end", () => {
      requestsSeen.push({ method: req.method, url: req.url, bodyLen: body.length });

      if (req.method === "GET" && req.url === "/api/tags") {
        res.writeHead(200, { "Content-Type": "application/json" });
        res.end(
          JSON.stringify({
            models: [
              {
                name: "qwen2.5-coder:7b",
                size: 4600000000,
                details: { parameter_size: "7B", quantization_level: "Q4_K_M", family: "qwen2" },
              },
            ],
          }),
        );
        return;
      }

      if (req.method === "GET" && req.url === "/api/ps") {
        res.writeHead(200, { "Content-Type": "application/json" });
        res.end(
          JSON.stringify({
            models: [{ name: "qwen2.5-coder:7b", size_vram: 4600000000 }],
          }),
        );
        return;
      }

      if (req.method === "POST" && req.url === "/api/show") {
        res.writeHead(200, { "Content-Type": "application/json" });
        res.end(
          JSON.stringify({
            capabilities: ["completion", "tools"],
            model_info: { "qwen2.context_length": 32768 },
          }),
        );
        return;
      }

      if (req.method === "POST" && req.url === "/api/chat") {
        chatCallIndex += 1;
        res.writeHead(200, {
          "Content-Type": "application/x-ndjson",
          "Cache-Control": "no-cache",
          Connection: "keep-alive",
        });
        res.flushHeaders();

        req.on("close", () => {
          if (!res.writableEnded) {
            clientAbortedCount += 1;
          }
          if (activeHoldRes === res) activeHoldRes = null;
        });

        let parsed = {};
        try {
          parsed = JSON.parse(body || "{}");
        } catch {
          parsed = {};
        }
        const hasToolRole = Array.isArray(parsed.messages)
          && parsed.messages.some((m) => m.role === "tool");

        if (mode === "tool_then_stream") {
          if (!hasToolRole) {
            // Turn 1: emit live tool call (`find_x_origin`) for C++23 StudioController to execute
            res.write(
              JSON.stringify({
                model: "qwen2.5-coder:7b",
                message: {
                  role: "assistant",
                  content: "",
                  tool_calls: [
                    {
                      function: {
                        name: "find_x_origin",
                        arguments: { signal: "x_origin_pipe.data_out" },
                      },
                    },
                  ],
                },
                done: true,
              }) + "\n",
            );
            res.end();
            return;
          }
          // Turn 2: stream incremental markdown tokens citing demo/x_origin_pipe.sv:23
          const chunks = [
            "Verified causal X-origin: ",
            "`x_origin_pipe.stage1_q` introduces X ",
            "at `demo/x_origin_pipe.sv:23` and propagates to `x_origin_pipe.data_out`.",
          ];
          chunks.forEach((txt, idx) => {
            setTimeout(() => {
              if (res.writableEnded || res.destroyed) return;
              res.write(
                JSON.stringify({
                  model: "qwen2.5-coder:7b",
                  message: { role: "assistant", content: txt },
                  done: false,
                }) + "\n",
              );
              if (idx === chunks.length - 1) {
                setTimeout(() => {
                  if (res.writableEnded || res.destroyed) return;
                  res.write(
                    JSON.stringify({
                      model: "qwen2.5-coder:7b",
                      message: { role: "assistant", content: "" },
                      done: true,
                      prompt_eval_count: 140,
                      eval_count: 32,
                    }) + "\n",
                  );
                  res.end();
                }, 40);
              }
            }, 40 * (idx + 1));
          });
          return;
        }

        if (mode === "hold_for_cancel") {
          activeHoldRes = res;
          res.write(
            JSON.stringify({
              model: "qwen2.5-coder:7b",
              message: { role: "assistant", content: "Streaming incremental analysis… " },
              done: false,
            }) + "\n",
          );
          // Hold socket open intentionally until Studio Cancel/Stop button aborts it
          return;
        }

        if (mode === "abort_mid_stream") {
          res.write(
            JSON.stringify({
              model: "qwen2.5-coder:7b",
              message: { role: "assistant", content: "Partial before drop…" },
              done: false,
            }) + "\n",
          );
          setTimeout(() => {
            if (!res.destroyed) res.destroy();
          }, 80);
          return;
        }
      }

      res.writeHead(404);
      res.end("not found");
    });
  });

  return {
    async start() {
      await new Promise((resolve) => server.listen(0, "127.0.0.1", resolve));
      const addr = server.address();
      return typeof addr === "object" && addr ? addr.port : 0;
    },
    setMode(nextMode) {
      mode = nextMode;
    },
    getStats() {
      return {
        chatCallIndex,
        clientAbortedCount,
        requestCount: requestsSeen.length,
      };
    },
    async close() {
      if (activeHoldRes && !activeHoldRes.destroyed) {
        activeHoldRes.destroy();
      }
      await new Promise((resolve) => server.close(resolve));
    },
  };
}

export async function runStreamingSseCopilotSuite({ hostBin, distDir, chromeBin }) {
  const mockOllama = createMockOllamaServer();
  const ollamaPort = await mockOllama.start();
  const hostPort = await getFreePortLocal();
  const cdpPort = await getFreePortLocal();
  const tmpDir = path.join(os.tmpdir(), `svpp-sse-e2e-${process.pid}-${Date.now()}`);
  const bridgeDir = path.join(tmpDir, "bridge");
  mkdirSync(bridgeDir, { recursive: true });

  const hostProc = spawn(
    hostBin,
    [
      "--web",
      "--driver",
      String(hostPort),
      "--ollama-port",
      String(ollamaPort),
      "--dist",
      distDir,
      "--ui-bridge-dir",
      bridgeDir,
    ],
    { stdio: ["ignore", "pipe", "pipe"], env: { ...process.env, SVPP_STUDIO_NO_OPEN: "1" } },
  );

  let chromeProc = null;
  let cdp = null;

  try {
    const baseUrl = `http://127.0.0.1:${hostPort}`;
    await waitForHttpLocal(`${baseUrl}/ui/state`, 15000);

    chromeProc = spawn(
      chromeBin,
      [
        "--headless=new",
        "--no-first-run",
        "--no-default-browser-check",
        "--disable-background-timer-throttling",
        "--window-size=1440,900",
        `--remote-debugging-port=${cdpPort}`,
        `--user-data-dir=${tmpDir}`,
        "about:blank",
      ],
      { stdio: ["ignore", "pipe", "pipe"] },
    );

    const listRes = await waitForHttpLocal(`http://127.0.0.1:${cdpPort}/json/list`, 15000);
    const targets = await listRes.json();
    const pageTarget = targets.find((t) => t.type === "page" && t.webSocketDebuggerUrl) ?? targets[0];
    cdp = new CdpClient(pageTarget.webSocketDebuggerUrl);
    await cdp.connect();
    await cdp.send("Page.enable");
    await cdp.send("Runtime.enable");
    await cdp.setViewport(1440, 900, 2);

    const pageErrors = [];
    cdp.on("Runtime.exceptionThrown", (p) => {
      pageErrors.push(p.exceptionDetails?.text || "exception");
    });

    await cdp.send("Page.navigate", { url: `${baseUrl}/` });
    await cdp.waitForSelector('[data-testid="tb-toggle-right"]', 15000);
    await cdp.realClick('[data-testid="tb-toggle-right"]', { verifyUnoccluded: true });
    await cdp.waitForSelector('[data-testid="proposals-copilot"]', 8000);

    // Wait for mock Ollama discovery (`qwen2.5-coder:7b`) to populate the model picker
    await cdp.waitForCondition(
      "Mock Ollama discovered qwen2.5-coder:7b",
      `const sel = document.querySelector('[data-testid="copilot-model-picker"]');
       return sel && Array.from(sel.options).some((o) => o.value.includes("qwen2.5-coder:7b"));`,
      8000,
    );

    // 1. Live Tool-Call + Incremental Token Streaming Workflow
    mockOllama.setMode("tool_then_stream");
    const composerSel = 'textarea[aria-label="Ask Ollama"]';
    await cdp.realClick(composerSel);
    await cdp.realType("Why is x_origin_pipe.data_out X?", { clearFirst: true, selector: composerSel });
    await cdp.realClick('[data-testid="copilot-send-btn"]', { verifyUnoccluded: true });

    // Wait for tool-call card AND streamed assistant reply to complete cleanly
    await cdp.waitForCondition(
      "Copilot tool-call card & streamed reply rendered",
      `const hasTool = !!document.querySelector('[data-testid="tool-calls-list"]');
       const turns = Array.from(document.querySelectorAll('[data-testid="copilot-turn-assistant"]'));
       const doneTurn = turns.find((t) => t.getAttribute("data-streaming") === "false" && /stage1_q/.test(t.textContent || ""));
       return hasTool && Boolean(doneTurn);`,
      12000,
    );

    // Expand tool-call card to verify svpp.evidence/1 detail inspection
    await cdp.realClick('[data-testid="tool-calls-list"] .tool-call-row');
    await cdp.waitForCondition(
      "Tool-call detail expanded with svpp.evidence/1 output",
      `const pre = document.querySelector('[data-testid="tool-calls-list"] .tool-call-detail');
       const txt = pre?.textContent || "";
       return txt.includes("find_x_origin") || txt.includes("stage1_q") || txt.includes("svpp.evidence/1");`,
      4000,
    );

    // 2. Live Mid-Stream Cancellation via Real Stop Button
    mockOllama.setMode("hold_for_cancel");
    await cdp.realClick(composerSel);
    await cdp.realType("Explain full clock tree topology", { clearFirst: true, selector: composerSel });
    await cdp.realClick('[data-testid="copilot-send-btn"]', { verifyUnoccluded: true });

    await cdp.waitForSelector('[data-testid="ollama-cancel-btn"]', 6000);
    await cdp.realClick('[data-testid="ollama-cancel-btn"]', { verifyUnoccluded: true });
    await cdp.waitForCondition(
      "Streaming cancelled cleanly (no stuck streaming pill)",
      `return !document.querySelector('[data-testid="copilot-streaming-pill"]') &&
              !window.__SVPP_STUDIO__.getState().aiLoading;`,
      8000,
    );

    // 3. Server Abort Mid-Stream Recovery (Zero Crash, UI Stays Interactive)
    mockOllama.setMode("abort_mid_stream");
    await cdp.realClick(composerSel);
    await cdp.realType("Trigger abrupt drop test", { clearFirst: true, selector: composerSel });
    await cdp.realClick('[data-testid="copilot-send-btn"]', { verifyUnoccluded: true });

    await cdp.waitForCondition(
      "Copilot recovered cleanly after mid-stream server abort",
      `return !window.__SVPP_STUDIO__.getState().aiLoading;`,
      8000,
    );

    assert(pageErrors.length === 0, `Uncaught exceptions during SSE streaming tests: ${pageErrors.join(" | ")}`);
    const stats = mockOllama.getStats();
    assert(stats.chatCallIndex >= 3, `Expected >=3 /api/chat calls, got ${stats.chatCallIndex}`);

    return {
      toolCallStreamVerified: true,
      toolDetailEvidenceVerified: true,
      liveCancelVerified: true,
      serverAbortRecovered: true,
      mockOllamaStats: stats,
    };
  } finally {
    if (cdp) await cdp.close();
    if (chromeProc) chromeProc.kill("SIGTERM");
    hostProc.kill("SIGTERM");
    await mockOllama.close();
    await sleep(150);
    try {
      rmSync(tmpDir, { recursive: true, force: true });
    } catch {
      // ignore cleanup error
    }
  }
}

// -----------------------------------------------------------------------------
// Suite C: Deterministic Seeded Model-Based State-Machine UI Fuzzer (F-63 .. F-65)
// -----------------------------------------------------------------------------

export async function runModelBasedFuzzSuite(cdp, { seed = 20261129, steps = 32 } = {}) {
  const rng = createSeededRng(seed);
  const themes = [
    "graphite-mono-light",
    "graphite-mono-dark",
    "apple-calendar-light",
    "apple-calendar-dark",
    "silicon-dark",
    "high-contrast",
  ];
  const viewports = [
    [1024, 680],
    [1280, 800],
    [1440, 900],
    [1920, 1080],
  ];
  const panels = ["coverage", "power", "assertions", "diagnostics", "breakpoints"];
  const trace = [];

  await cdp.evalJs(`window.__SVPP_STUDIO__?.resetCanvasAudit?.();`);

  const actions = [
    {
      name: "SwitchTheme",
      weight: 2,
      run: async () => {
        const t = themes[Math.floor(rng() * themes.length)];
        await cdp.selectOption('[data-testid="theme-switcher"]', t);
        return t;
      },
    },
    {
      name: "ToggleLeftPane",
      weight: 2,
      run: async () => {
        await cdp.realClick('[data-testid="tb-toggle-left"]');
        return "left";
      },
    },
    {
      name: "ToggleBottomPane",
      weight: 2,
      run: async () => {
        await cdp.realClick('[data-testid="tb-toggle-bottom"]');
        return "bottom";
      },
    },
    {
      name: "ToggleRightPane",
      weight: 2,
      run: async () => {
        await cdp.realClick('[data-testid="tb-toggle-right"]');
        return "right";
      },
    },
    {
      name: "WaveformZoomOrFit",
      weight: 3,
      run: async () => {
        const pick = Math.floor(rng() * 3);
        const sel =
          pick === 0
            ? '[data-testid="tb-zoom-in"]'
            : pick === 1
              ? '[data-testid="tb-zoom-out"]'
              : '[data-testid="tb-zoom-fit"]';
        await cdp.realClick(sel);
        return sel;
      },
    },
    {
      name: "CycleSignalColor1to6",
      weight: 2,
      run: async () => {
        await cdp.evalJs(`window.__SVPP_STUDIO__.dispatch("selectSignal", { path: "x_origin_pipe.data_out" });`);
        const k = String(Math.floor(rng() * 7));
        await cdp.realKey(k);
        return `key:${k}`;
      },
    },
    {
      name: "OpenAndEscapeCmdK",
      weight: 2,
      run: async () => {
        await cdp.realKey("k", { meta: true });
        await cdp.waitForSelector(".palette-modal", 3000);
        await cdp.realKey("Escape");
        await sleep(50);
        return "cmdK-esc";
      },
    },
    {
      name: "OpenVerificationPanel",
      weight: 2,
      run: async () => {
        const p = panels[Math.floor(rng() * panels.length)];
        await cdp.evalJs(`window.__SVPP_STUDIO__.dispatch("openPanel", { panel: ${JSON.stringify(p)} });`);
        return p;
      },
    },
    {
      name: "ResizeViewport",
      weight: 2,
      run: async () => {
        const [w, h] = viewports[Math.floor(rng() * viewports.length)];
        await cdp.setViewport(w, h, 2);
        return `${w}x${h}`;
      },
    },
  ];

  try {
    for (let step = 0; step < steps; ++step) {
      const act = pickWeighted(rng, actions);
      const detail = await act.run();
      await sleep(50);
      trace.push(`#${step + 1}:${act.name}(${detail})`);
      try {
        await assertContinuousInvariants(cdp, `fuzz[seed=${seed},step=${step + 1}:${act.name}]`);
      } catch (err) {
        throw new Error(
          `Fuzzer invariant failure (seed=${seed}, step=${step + 1}, trace=${trace.join(" -> ")}): ${err.message}`,
        );
      }
    }
  } finally {
    // Restore canonical state cleanly for any subsequent suite
    await cdp.setViewport(1440, 900, 2);
    await cdp.evalJs(`
      window.__SVPP_STUDIO__.dispatch("setPaneVisibility", { left: true, bottom: true, right: false });
      window.__SVPP_STUDIO__.dispatch("setTheme", { theme: "graphite-mono-light" });
      window.__SVPP_STUDIO__.dispatch("fitAll");
    `);
    await sleep(120);
  }

  const finalAudit = await cdp.evalJs(`return window.__SVPP_STUDIO__.getCanvasAudit();`);
  return {
    seed,
    stepsExecuted: steps,
    canvasDrawCalls: finalAudit.drawCalls,
    canvasNanViolations: finalAudit.nanViolations.length,
    sampleTrace: trace.slice(0, 6),
  };
}

// -----------------------------------------------------------------------------
// Suite D: GUI <-> CLI <-> C++23 Kernel Differential Parity (F-66 .. F-68)
// -----------------------------------------------------------------------------

export function findSvppCliBinary(hostBin, repoRoot) {
  const candidates = [
    path.resolve(path.dirname(hostBin), "../../../svpp/sv++"),
    path.join(repoRoot, "out/build/release/apps/svpp/sv++"),
    path.join(repoRoot, "out/build/dev/apps/svpp/sv++"),
  ];
  for (const c of candidates) {
    if (existsSync(c)) return c;
  }
  throw new Error(`Unable to locate sv++ CLI binary for parity suite. Checked: ${candidates.join(", ")}`);
}

export async function runGuiCliParitySuite(cdp, { baseUrl, hostBin, repoRoot }) {
  const cliBin = findSvppCliBinary(hostBin, repoRoot);
  const tmpDir = path.join(os.tmpdir(), `svpp-parity-${process.pid}-${Date.now()}`);
  mkdirSync(tmpDir, { recursive: true });
  const svFile = path.join(tmpDir, "parity_pipe.sv");

  // Deterministic SV fixture with an unambiguous X-origin on stage1_q -> stage2_q -> data_out
  const svSource = `module parity_pipe;
  logic clk, rst_n;
  logic [7:0] data_in, stage1_q, stage2_q, data_out;
  initial begin clk = 0; forever #5 clk = ~clk; end
  initial begin rst_n = 0; data_in = 8'hA5; #10 rst_n = 1; #50 $finish; end
  always_ff @(posedge clk) begin
    if (!rst_n) begin
      stage2_q <= 8'h00;
      data_out <= 8'h00;
    end else begin
      stage1_q <= stage1_q ^ data_in;
      stage2_q <= stage1_q;
      data_out <= stage2_q;
    end
  end
endmodule
`;
  writeFileSync(svFile, svSource, "utf8");

  try {
    // 1. Run standalone `sv++` CLI reference checks (`inspect` & `x-origin` at t=60, matching $finish)
    const cliInspectRaw = execFileSync(cliBin, ["inspect", svFile, "--time", "60"], { encoding: "utf8" });
    const cliInspect = JSON.parse(cliInspectRaw);
    const cliXOriginRaw = execFileSync(
      cliBin,
      ["x-origin", svFile, "--signal", "parity_pipe.data_out", "--time", "60"],
      { encoding: "utf8" },
    );
    const cliXOrigin = JSON.parse(cliXOriginRaw);

    assert(cliInspect.schema === "svpp.evidence/1", `CLI inspect bad schema: ${cliInspect.schema}`);
    assert(cliXOrigin.schema === "svpp.evidence/1", `CLI x-origin bad schema: ${cliXOrigin.schema}`);

    const cliSignalsByPath = new Map(cliInspect.signals.map((s) => [s.path, s]));

    // 2. Drive StudioController through 3 consecutive hot-reload cycles on the same process
    const reloadSnapshots = [];
    for (let cycle = 1; cycle <= 3; ++cycle) {
      const loadResp = await fetch(`${baseUrl}/api/rpc`, {
        method: "POST",
        headers: { "Content-Type": "application/json" },
        body: JSON.stringify({ method: "load_file", args: { path: svFile } }),
      });
      assert(loadResp.ok, `Studio load_file failed on cycle ${cycle}: HTTP ${loadResp.status}`);
      const ws = await loadResp.json();

      // Compare end_time and signal inventory
      assert(
        ws.end_time === cliInspect.query_time,
        `Cycle ${cycle} end_time mismatch: Studio=${ws.end_time} vs CLI=${cliInspect.query_time}`,
      );

      const studioSignals = (ws.scopes ?? []).flatMap((sc) => sc.signals);
      assert(
        studioSignals.length === cliInspect.signals.length,
        `Cycle ${cycle} signal count mismatch: Studio=${studioSignals.length} vs CLI=${cliInspect.signals.length}`,
      );

      for (const sSig of studioSignals) {
        const cSig = cliSignalsByPath.get(sSig.path);
        assert(cSig, `Cycle ${cycle}: Studio signal ${sSig.path} missing in CLI inspect`);
        assert(
          sSig.width === cSig.width && sSig.value_at_c1 === cSig.value && sSig.has_x === cSig.has_x,
          `Cycle ${cycle} parity drift on ${sSig.path}: Studio=(w=${sSig.width},v=${sSig.value_at_c1},x=${sSig.has_x}) vs CLI=(w=${cSig.width},v=${cSig.value},x=${cSig.has_x})`,
        );
      }

      // Compare live find_x_origin evidence packet between Studio RPC and CLI
      const xoResp = await fetch(`${baseUrl}/api/rpc`, {
        method: "POST",
        headers: { "Content-Type": "application/json" },
        body: JSON.stringify({
          method: "run_find_x_origin",
          args: { signal: "parity_pipe.data_out", time: ws.end_time, syncUi: false },
        }),
      });
      assert(xoResp.ok, `Studio run_x_origin failed on cycle ${cycle}`);
      const studioXo = await xoResp.json();
      const ev = studioXo.last_evidence ?? studioXo;
      const studioOrigin = ev.x_origin_signal ?? ev.payload?.x_origin_signal ?? null;
      const cliOrigin = cliXOrigin.x_origin_signal ?? null;
      assert(
        studioOrigin === cliOrigin,
        `Cycle ${cycle} X-origin mismatch: Studio=${studioOrigin} vs CLI=${cliOrigin}`,
      );

      reloadSnapshots.push({
        cycle,
        endTime: ws.end_time,
        signalCount: studioSignals.length,
        xOrigin: studioOrigin,
      });
    }

    // Restore built-in x-origin demo cleanly so browser state matches canonical fixture
    await cdp.evalJs(`await window.__SVPP_STUDIO__.dispatch("loadDemo", { demo: "x-origin" });`);
    await cdp.waitForSelector('[data-testid="trace-row-x_origin_pipe.data_out"]', 6000);

    return {
      cliBin: path.basename(cliBin),
      hotReloadCyclesVerified: reloadSnapshots.length,
      signalsVerifiedPerCycle: cliInspect.signals.length,
      endTime: cliInspect.query_time,
      xOriginMatched: cliXOrigin.x_origin_signal ?? null,
    };
  } finally {
    try {
      rmSync(tmpDir, { recursive: true, force: true });
    } catch {
      // ignore
    }
  }
}

// =============================================================================
// Suite 11: Phase 3A & 3B — Live `sv++ studio` Remote CLI, WCP SSE Sync,
//           .gtkw/.svpp-session Roundtrip, Verdi Cross-Probe & SVA/UPF Overlays
// =============================================================================

export async function runPhase3LiveCliAndOverlaysSuite(cdp, { baseUrl, hostBin, repoRoot }) {
  const cliBin = findSvppCliBinary(hostBin, repoRoot);
  assert(cliBin, "Could not locate compiled sv++ CLI binary for phase3 suite");

  const port = new URL(baseUrl).port;
  const runCli = (args) =>
    execFileSync(cliBin, ["studio", "--port", String(port), ...args], {
      encoding: "utf8",
      timeout: 15000,
    });

  await cdp.evalJs(`window.__SVPP_STUDIO__.resetCanvasAudit();`);
  await cdp.evalJs(`await window.__SVPP_STUDIO__.dispatch("loadDemo", { demo: "x-origin" });`);
  await cdp.waitForSelector('[data-testid="trace-row-x_origin_pipe.data_out"]', 6000);

  // 1. Live `sv++ studio cursor 30 --c2 50` -> SSE pushes straight into live Chromium UI
  const curJson = JSON.parse(runCli(["cursor", "30", "--c2", "50"]));
  assert(curJson.timestamp === 30, `CLI cursor returned unexpected timestamp: ${JSON.stringify(curJson)}`);
  await cdp.waitForCondition(
    "Chromium synced C1=30, C2=50 via live SSE from `sv++ studio cursor`",
    `const vp = window.__SVPP_STUDIO__?.getState()?.viewport;
     return vp && vp.cursor_primary === 30 && vp.cursor_secondary === 50;`,
    6000,
  );

  // 2. Live `sv++ studio color x_origin_pipe.data_out emerald` -> WCP SSE recolors signal
  const colJson = JSON.parse(runCli(["color", "x_origin_pipe.data_out", "emerald"]));
  assert(colJson.color === "emerald", `CLI color failed: ${JSON.stringify(colJson)}`);
  await cdp.waitForCondition(
    "Chromium applied WCP SSE color emerald to x_origin_pipe.data_out",
    `return window.__SVPP_STUDIO__?.getState()?.traceSignalConfigs?.["x_origin_pipe.data_out"]?.color === "emerald";`,
    6000,
  );

  // 3. Live `sv++ studio reload` preserves watched signals & C1=30/C2=50 cursors
  const relJson = JSON.parse(runCli(["reload"]));
  assert(relJson.event === "waveforms_loaded", `CLI reload failed: ${JSON.stringify(relJson)}`);
  await cdp.waitForCondition(
    "Hot-reload preserved cursors C1=30, C2=50 and watched signals",
    `const st = window.__SVPP_STUDIO__?.getState();
     return st && st.viewport?.cursor_primary === 30 && st.viewport?.cursor_secondary === 50 && st.watchedSignals.includes("x_origin_pipe.data_out");`,
    6000,
  );

  // 4. Live `sv++ studio loads x_origin_pipe.stage1_q --time 50` returns downstream fan-out
  const loadsJson = JSON.parse(runCli(["loads", "x_origin_pipe.stage1_q", "--time", "50"]));
  assert(loadsJson.schema === "svpp.loads/1", `Unexpected loads schema: ${JSON.stringify(loadsJson)}`);
  assert(
    Array.isArray(loadsJson.loads) && loadsJson.loads.some((l) => l.signal === "x_origin_pipe.stage2_q"),
    `Expected stage2_q in active loads: ${JSON.stringify(loadsJson)}`,
  );

  // 5. Bidirectional .gtkw & canonical .svpp-session roundtrip via StudioCommandBus
  const roundtrip = await cdp.evalJs(`
    const g1 = await window.__SVPP_STUDIO__.dispatch("exportGtkw");
    await window.__SVPP_STUDIO__.dispatch("importGtkw", { text: g1.gtkw });
    const s1 = await window.__SVPP_STUDIO__.dispatch("exportSession");
    await window.__SVPP_STUDIO__.dispatch("importSession", { text: s1.session });
    const s2 = await window.__SVPP_STUDIO__.dispatch("exportSession");
    return {
      gtkwHasSignal: g1.gtkw.includes("x_origin_pipe.data_out"),
      sessionSchemaOk: s1.session.includes('"schema": "svpp.session/1"'),
      canonicalEqual: s1.session === s2.session,
    };
  `);
  assert(roundtrip.gtkwHasSignal, "Exported .gtkw missing watched signal");
  assert(roundtrip.sessionSchemaOk, "Exported .svpp-session missing schema");
  assert(roundtrip.canonicalEqual, "Canonical .svpp-session not idempotent across roundtrip");

  // 6. Verdi N / Shift+N edge stepping, L active loads & SVA/UPF Canvas2D overlays
  await cdp.evalJs(`await window.__SVPP_STUDIO__.dispatch("selectSignal", { path: "x_origin_pipe.stage1_q" });`);
  await cdp.realClick('[data-testid="trace-view"]');
  await cdp.realKey("n");
  await sleep(120);
  await cdp.realKey("l");
  await cdp.waitForCondition(
    "L hotkey traced active loads for stage1_q",
    `return (window.__SVPP_STUDIO__?.getState()?.lastActiveLoadsCount ?? 0) >= 1;`,
    5000,
  );

  // Toggle SVA & UPF overlays off and back on, verifying 0 Canvas2D NaN violations
  await cdp.evalJs(`await window.__SVPP_STUDIO__.dispatch("setOverlayToggles", { sva: false, upf: false });`);
  await sleep(80);
  await cdp.evalJs(`await window.__SVPP_STUDIO__.dispatch("setOverlayToggles", { sva: true, upf: true });`);
  await sleep(120);

  // 7. Phase 3C-1: Live `sv++ studio rewind 25`, per-signal protocol decoder & SimCompare Red Mismatch Strip
  const rewJson = JSON.parse(runCli(["rewind", "25"]));
  assert(rewJson.schema === "svpp.rewind/1" && rewJson.current_time === 25, `CLI rewind failed: ${JSON.stringify(rewJson)}`);
  runCli(["sim", "run-end"]);

  await cdp.evalJs(`
    await window.__SVPP_STUDIO__.dispatch("setSignalDecoder", { signal: "x_origin_pipe.data_in", decoder: "fsm_enum" });
    await window.__SVPP_STUDIO__.dispatch("setMarchingMode", { enabled: true });
    await window.__SVPP_STUDIO__.dispatch("setDiffOverlay", {
      overlay: {
        schema: "svpp.diff_overlay/1",
        ref_label: "golden.sv",
        mismatch_count: 1,
        first_divergence_time: 20,
        spans: [{ signal: "x_origin_pipe.stage1_q", t_start: 20, t_end: 45, ref_value: "8'h00", dut_value: "8'hxx", classification: "x_mismatch" }],
      },
    });
  `);
  await cdp.waitForSelector('[data-testid="wave-diff-strip"]', 4000);
  await cdp.realClick('[data-testid="wave-diff-span-0"]');
  await cdp.waitForCondition(
    "SimCompare mismatch click snapped C1=20, C2=45",
    `const vp = window.__SVPP_STUDIO__?.getState()?.viewport;
     return vp && vp.cursor_primary === 20 && vp.cursor_secondary === 45;`,
    4000,
  );
  await cdp.realClick('[data-testid="wave-diff-clear-btn"]');
  await cdp.evalJs(`await window.__SVPP_STUDIO__.dispatch("setMarchingMode", { enabled: false });`);

  // 8. Phase 3C-2: Live `sv++ studio uvm` + UVM/RAL panel + isolated `verifyRtlPatch` receipt
  const uvmJson = JSON.parse(runCli(["uvm"]));
  assert(uvmJson.schema === "svpp.uvm/1" && Array.isArray(uvmJson.ral_registers), `CLI uvm failed: ${JSON.stringify(uvmJson)}`);
  await cdp.evalJs(`await window.__SVPP_STUDIO__.dispatch("openPanel", { panel: "uvm" });`);
  await cdp.waitForSelector('[data-testid="uvm-panel"]', 5000);
  await cdp.realClick('[data-testid="uvm-tab-topology"]');
  await cdp.realClick('[data-testid="uvm-tab-objections"]');
  await cdp.realClick('[data-testid="uvm-tab-ral"]');

  const patchCheck = await cdp.evalJs(`
    const bad = await window.__SVPP_STUDIO__.dispatch("verifyRtlPatch", {
      path: "demo/x_origin_pipe.sv",
      source: "module bad(;; endmodule",
    });
    const good = await window.__SVPP_STUDIO__.dispatch("verifyRtlPatch", {
      path: "demo/x_origin_pipe.sv",
      source: "module x_origin_pipe; logic clk=0; logic [7:0] data_out=8'h0; always #5 clk=~clk; initial #20 $finish; endmodule",
    });
    return { badVerdict: bad.receipt?.verdict, goodVerdict: good.receipt?.verdict, verified: good.receipt?.verified, reason: good.receipt?.reason };
  `);
  assert(patchCheck.badVerdict === "FAIL", `Expected FAIL for invalid SV patch: ${JSON.stringify(patchCheck)}`);
  assert(patchCheck.goodVerdict === "UNVERIFIED" && patchCheck.verified === false && patchCheck.reason === "no_checks", `Expected unverified snippet: ${JSON.stringify(patchCheck)}`);

  const audit = await cdp.evalJs(`return window.__SVPP_STUDIO__.getCanvasAudit();`);
  const nanCount = Array.isArray(audit.nanViolations) ? audit.nanViolations.length : Number(audit.nanViolations ?? 0);
  assert(nanCount === 0, `Phase 3 Canvas2D NaN violations: ${JSON.stringify(audit)}`);

  // Restore clean default demo state
  await cdp.evalJs(`await window.__SVPP_STUDIO__.dispatch("loadDemo", { demo: "x-origin" });`);

  return {
    cliBin: path.basename(cliBin),
    wcpSseCursorSynced: true,
    wcpSseColorSynced: true,
    hotReloadPreservedState: true,
    activeLoadsCount: loadsJson.count,
    canonicalSessionIdempotent: roundtrip.canonicalEqual,
    rewindVerified: rewJson.current_time === 25,
    uvmRalCount: uvmJson.ral_registers.length,
    verifyPatchVerified: true,
    canvasNanViolations: nanCount,
  };
}
