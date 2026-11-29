#!/usr/bin/env node
// =============================================================================
// apps/svpp-studio/scripts/e2e_browser_test.mjs
// Zero-dependency Layer 2 Real-Browser CDP End-to-End Verification Suite
// =============================================================================
// Launches live C++23 `svpp-studio --web` (serving built `dist/` + live RPCs)
// and drives real headless Chrome/Chromium over Chrome DevTools Protocol (CDP)
// using Node.js native WebSocket & fetch (zero npm dependencies).
//
// Usage:
//   node scripts/e2e_browser_test.mjs [--host-bin <path>] [--screenshot <png>]
// =============================================================================

import { spawn } from "node:child_process";
import { existsSync, mkdirSync, rmSync, statSync, writeFileSync } from "node:fs";
import net from "node:net";
import os from "node:os";
import path from "node:path";
import process from "node:process";
import { fileURLToPath } from "node:url";

const __dirname = path.dirname(fileURLToPath(import.meta.url));
const STUDIO_DIR = path.resolve(__dirname, "..");
const REPO_ROOT = path.resolve(STUDIO_DIR, "../..");

function parseArgs(argv) {
  const out = { hostBin: null, screenshot: null };
  for (let i = 2; i < argv.length; ++i) {
    if (argv[i] === "--host-bin" && argv[i + 1]) {
      out.hostBin = path.resolve(argv[++i]);
    } else if (argv[i] === "--screenshot" && argv[i + 1]) {
      out.screenshot = path.resolve(argv[++i]);
    }
  }
  return out;
}

function findStudioBinary(explicitPath) {
  if (explicitPath && existsSync(explicitPath)) return explicitPath;
  const candidates = [
    path.join(REPO_ROOT, "out/build/dev/apps/svpp-studio/host/svpp-studio"),
    path.join(REPO_ROOT, "out/build/release/apps/svpp-studio/host/svpp-studio"),
    path.join(REPO_ROOT, "build/dev/apps/svpp-studio/host/svpp-studio"),
  ];
  const found = candidates.filter((c) => existsSync(c));
  if (found.length > 0) {
    found.sort((a, b) => statSync(b).mtimeMs - statSync(a).mtimeMs);
    return found[0];
  }
  throw new Error(`Unable to locate svpp-studio binary. Checked:\n${candidates.join("\n")}`);
}

function findChromeBinary() {
  const candidates = [
    process.env.SVPP_CHROME_BIN,
    "/Applications/Google Chrome.app/Contents/MacOS/Google Chrome",
    path.join(
      os.homedir(),
      "Library/Caches/ms-playwright/chromium_headless_shell-1255/chrome-headless-shell-mac-arm64/chrome-headless-shell",
    ),
    "/usr/bin/google-chrome",
    "/usr/bin/chromium",
    "/usr/bin/chromium-browser",
  ].filter(Boolean);
  for (const c of candidates) {
    if (existsSync(c)) return c;
  }
  throw new Error(`Unable to locate headless Chrome/Chromium binary. Checked: ${candidates.join(", ")}`);
}

async function getFreePort() {
  return new Promise((resolve, reject) => {
    const srv = net.createServer();
    srv.unref();
    srv.on("error", reject);
    srv.listen(0, "127.0.0.1", () => {
      const addr = srv.address();
      const port = typeof addr === "object" && addr ? addr.port : 0;
      srv.close(() => resolve(port));
    });
  });
}

async function sleep(ms) {
  return new Promise((r) => setTimeout(r, ms));
}

async function waitForHttp(url, timeoutMs = 15000) {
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
    await sleep(120);
  }
  throw new Error(`Timed out waiting for ${url}: ${lastErr}`);
}

class CdpClient {
  constructor(wsUrl) {
    this.wsUrl = wsUrl;
    this.ws = null;
    this.nextId = 1;
    this.pending = new Map();
    this.listeners = new Map();
  }

  async connect() {
    this.ws = new WebSocket(this.wsUrl);
    await new Promise((resolve, reject) => {
      this.ws.addEventListener("open", () => resolve(), { once: true });
      this.ws.addEventListener("error", (ev) => reject(new Error(`CDP WS error: ${ev.message ?? ev}`)), {
        once: true,
      });
    });
    this.ws.addEventListener("message", (ev) => {
      const msg = JSON.parse(String(ev.data));
      if (msg.id !== undefined && this.pending.has(msg.id)) {
        const { resolve, reject } = this.pending.get(msg.id);
        this.pending.delete(msg.id);
        if (msg.error) reject(new Error(`CDP error ${msg.error.code}: ${msg.error.message}`));
        else resolve(msg.result ?? {});
      } else if (msg.method && this.listeners.has(msg.method)) {
        for (const fn of this.listeners.get(msg.method)) fn(msg.params ?? {});
      }
    });
  }

  on(method, fn) {
    if (!this.listeners.has(method)) this.listeners.set(method, []);
    this.listeners.get(method).push(fn);
  }

  send(method, params = {}) {
    const id = this.nextId++;
    return new Promise((resolve, reject) => {
      this.pending.set(id, { resolve, reject });
      this.ws.send(JSON.stringify({ id, method, params }));
    });
  }

  async evalJs(expression) {
    const res = await this.send("Runtime.evaluate", {
      expression: `(async () => { ${expression} })()`,
      awaitPromise: true,
      returnByValue: true,
    });
    if (res.exceptionDetails) {
      const desc = res.exceptionDetails.exception?.description || res.exceptionDetails.text || "JS exception";
      throw new Error(`Browser JS error: ${desc}`);
    }
    return res.result?.value;
  }

  async waitForSelector(selector, timeoutMs = 10000) {
    const deadline = Date.now() + timeoutMs;
    while (Date.now() < deadline) {
      const found = await this.evalJs(`return !!document.querySelector(${JSON.stringify(selector)});`);
      if (found) return;
      await sleep(80);
    }
    throw new Error(`Timed out waiting for selector: ${selector}`);
  }

  async waitForCondition(desc, jsBody, timeoutMs = 10000) {
    const deadline = Date.now() + timeoutMs;
    while (Date.now() < deadline) {
      const ok = await this.evalJs(jsBody);
      if (ok) return ok;
      await sleep(80);
    }
    throw new Error(`Timed out waiting for condition: ${desc}`);
  }

  async clickTestId(testId) {
    const sel = `[data-testid="${testId}"]`;
    await this.waitForSelector(sel);
    const clicked = await this.evalJs(`
      const el = document.querySelector(${JSON.stringify(sel)});
      if (!el) return false;
      if (el.disabled) throw new Error("Button is disabled: " + ${JSON.stringify(testId)});
      el.scrollIntoView({ block: "nearest", inline: "nearest" });
      el.click();
      return true;
    `);
    if (!clicked) throw new Error(`Failed to click [data-testid="${testId}"]`);
  }

  async setInputValue(testId, value) {
    const sel = `[data-testid="${testId}"]`;
    await this.waitForSelector(sel);
    await this.evalJs(`
      const el = document.querySelector(${JSON.stringify(sel)});
      const proto = el.tagName === "SELECT" ? HTMLSelectElement.prototype : HTMLInputElement.prototype;
      const setter = Object.getOwnPropertyDescriptor(proto, "value").set;
      setter.call(el, ${JSON.stringify(String(value))});
      el.dispatchEvent(new Event("input", { bubbles: true }));
      el.dispatchEvent(new Event("change", { bubbles: true }));
    `);
  }

  async close() {
    if (this.ws) {
      try {
        this.ws.close();
      } catch {
        // ignore
      }
    }
  }
}

function assert(cond, msg) {
  if (!cond) throw new Error(`Assertion failed: ${msg}`);
}

async function run() {
  const args = parseArgs(process.argv);
  const hostBin = findStudioBinary(args.hostBin);
  const chromeBin = findChromeBinary();
  const distDir = path.join(STUDIO_DIR, "dist");
  if (!existsSync(path.join(distDir, "index.html"))) {
    throw new Error(`Built Studio UI missing at ${distDir}/index.html — run 'npm run build' first.`);
  }

  const hostPort = await getFreePort();
  const cdpPort = await getFreePort();
  const tmpProfile = path.join(os.tmpdir(), `svpp-cdp-e2e-${process.pid}-${Date.now()}`);
  mkdirSync(tmpProfile, { recursive: true });

  const hostLogs = [];
  const bridgeDir = path.join(tmpProfile, "bridge");
  mkdirSync(bridgeDir, { recursive: true });
  const hostProc = spawn(
    hostBin,
    ["--web", "--driver", String(hostPort), "--dist", distDir, "--ui-bridge-dir", bridgeDir],
    {
      cwd: STUDIO_DIR,
      stdio: ["ignore", "pipe", "pipe"],
      env: { ...process.env, SVPP_STUDIO_NO_OPEN: "1" },
    },
  );
  hostProc.stdout.on("data", (d) => hostLogs.push(String(d)));
  hostProc.stderr.on("data", (d) => hostLogs.push(String(d)));

  let chromeProc = null;
  let cdp = null;

  try {
    const baseUrl = `http://127.0.0.1:${hostPort}`;
    await waitForHttp(`${baseUrl}/ui/state`, 15000);
    console.log(`[e2e] Live svpp-studio host ready at ${baseUrl}`);

    chromeProc = spawn(
      chromeBin,
      [
        "--headless=new",
        "--disable-gpu",
        "--no-first-run",
        "--no-default-browser-check",
        "--window-size=1440,900",
        `--remote-debugging-port=${cdpPort}`,
        `--user-data-dir=${tmpProfile}`,
        "about:blank",
      ],
      { stdio: ["ignore", "pipe", "pipe"] },
    );

    const listRes = await waitForHttp(`http://127.0.0.1:${cdpPort}/json/list`, 15000);
    const targets = await listRes.json();
    const pageTarget = targets.find((t) => t.type === "page" && t.webSocketDebuggerUrl) ?? targets[0];
    assert(pageTarget && pageTarget.webSocketDebuggerUrl, "No CDP page target found");

    cdp = new CdpClient(pageTarget.webSocketDebuggerUrl);
    await cdp.connect();

    const pageErrors = [];
    const consoleErrors = [];
    await cdp.send("Page.enable");
    await cdp.send("Runtime.enable");
    await cdp.send("Emulation.setDeviceMetricsOverride", {
      width: 1440,
      height: 900,
      deviceScaleFactor: 2,
      mobile: false,
    });

    cdp.on("Runtime.exceptionThrown", (params) => {
      pageErrors.push(params.exceptionDetails?.exception?.description || params.exceptionDetails?.text || "exception");
    });
    cdp.on("Runtime.consoleAPICalled", (params) => {
      if (params.type === "error") {
        const text = (params.args ?? []).map((a) => a.value ?? a.description ?? "").join(" ");
        // Ignore benign offline Ollama / favicon noise if Ollama daemon isn't running
        if (!text.includes("11434") && !text.includes("favicon")) {
          consoleErrors.push(text);
        }
      }
    });

    // 1. Navigate & verify clean boot
    await cdp.send("Page.navigate", { url: `${baseUrl}/` });
    await cdp.waitForSelector('[data-testid="dockview-workspace"]', 15000);
    await cdp.waitForSelector('[data-testid="design-tree"]', 10000);
    await cdp.waitForSelector('[data-testid="trace-view"]', 10000);
    await cdp.waitForSelector('[data-testid="trace-row-x_origin_pipe.data_in"]', 10000);
    console.log("[e2e] 1/7 Studio booted cleanly with DesignTree + TraceView");

    // Verify normalized waveform C1 value has NO double prefix
    const initVal = await cdp.evalJs(
      `return document.querySelector('[data-testid="trace-val-x_origin_pipe.data_in"]')?.textContent?.trim() ?? "";`,
    );
    assert(!initVal.includes("8'h8'h") && !initVal.includes("0x8'h"), `Double prefix detected: ${initVal}`);

    // 2. Click every top-bar icon button (Sim Transport, Zoom, Theme, Command Palette)
    await cdp.clickTestId("tb-sim-reset");
    await cdp.waitForCondition(
      "sim reset to t=0",
      `return (document.querySelector('[data-testid="sim-clock-pill"]')?.textContent ?? "").includes("t=0");`,
    );
    await cdp.clickTestId("tb-sim-step-delta");
    await sleep(150);
    await cdp.clickTestId("tb-sim-step-time");
    await sleep(150);
    await cdp.clickTestId("tb-sim-run-50");
    await cdp.waitForCondition(
      "sim advanced past t=0 and idle",
      `const txt = document.querySelector('[data-testid="sim-clock-pill"]')?.textContent ?? "";
       const m = txt.match(/t=(\\d+)/);
       const resetBtn = document.querySelector('[data-testid="tb-sim-reset"]');
       return m && Number(m[1]) >= 20 && resetBtn && !resetBtn.disabled;`,
    );
    // Reset then exercise Run to End deterministically (in case +50t already reached $finish)
    await cdp.clickTestId("tb-sim-reset");
    await cdp.waitForCondition(
      "sim reset before run-to-end",
      `const btn = document.querySelector('[data-testid="tb-sim-run-end"]');
       return (document.querySelector('[data-testid="sim-clock-pill"]')?.textContent ?? "").includes("t=0") && btn && !btn.disabled;`,
    );
    await cdp.clickTestId("tb-sim-run-end");
    await cdp.waitForCondition(
      "sim ran to end",
      `const txt = document.querySelector('[data-testid="sim-clock-pill"]')?.textContent ?? "";
       const m = txt.match(/t=(\\d+)/);
       return m && Number(m[1]) >= 50;`,
    );

    await cdp.clickTestId("tb-zoom-in");
    await cdp.clickTestId("tb-zoom-out");
    await cdp.clickTestId("tb-zoom-fit");

    // Theme toggle cycle + restore Light
    const themeBefore = await cdp.evalJs(`return document.documentElement.dataset.theme || "";`);
    await cdp.clickTestId("tb-theme-toggle");
    const themeAfter = await cdp.evalJs(`return document.documentElement.dataset.theme || "";`);
    assert(themeBefore !== themeAfter, `Theme toggle did not change data-theme (${themeBefore} -> ${themeAfter})`);
    await cdp.setInputValue("theme-switcher", "calendar-light");

    // Command Palette open & Escape close
    await cdp.clickTestId("tb-command-palette");
    await cdp.waitForSelector('.palette-modal, [role="dialog"]', 5000);
    await cdp.evalJs(`window.dispatchEvent(new KeyboardEvent("keydown", { key: "Escape", bubbles: true }));`);
    await sleep(150);
    console.log("[e2e] 2/7 Top-bar icon buttons (Sim Transport, Zoom, Theme, CmdPalette) verified");

    // 3. Right-click Trace Context Menu: change radix Hex -> Dec -> Hex, then Remove trace
    await cdp.evalJs(`
      const row = document.querySelector('[data-testid="trace-row-x_origin_pipe.data_in"]');
      const rect = row.getBoundingClientRect();
      row.dispatchEvent(new MouseEvent("contextmenu", {
        bubbles: true, cancelable: true, clientX: rect.left + 40, clientY: rect.top + 10
      }));
    `);
    await cdp.waitForSelector('[data-testid="trace-context-menu"]', 5000);
    await cdp.clickTestId("ctx-radix-dec");
    await cdp.waitForCondition(
      "radix changed to decimal 1",
      `return (document.querySelector('[data-testid="trace-val-x_origin_pipe.data_in"]')?.textContent?.trim() ?? "") === "1";`,
    );
    // Open context menu again and remove `x_origin_pipe.data_in` so we can prove real Explorer -> Waveform DnD restores it
    await cdp.evalJs(`
      const row = document.querySelector('[data-testid="trace-row-x_origin_pipe.data_in"]');
      const rect = row.getBoundingClientRect();
      row.dispatchEvent(new MouseEvent("contextmenu", {
        bubbles: true, cancelable: true, clientX: rect.left + 40, clientY: rect.top + 10
      }));
    `);
    await cdp.waitForSelector('[data-testid="ctx-action-remove"]', 5000);
    await cdp.clickTestId("ctx-action-remove");
    await cdp.waitForCondition(
      "trace removed from waveform",
      `return !document.querySelector('[data-testid="trace-row-x_origin_pipe.data_in"]');`,
    );
    console.log("[e2e] 3/7 Trace right-click context menu (Radix Hex->Dec + Remove) verified");

    // 4. Real DOM Drag-and-Drop from DesignTree onto TraceView
    await cdp.evalJs(`
      const src = document.querySelector('[data-testid="tree-sig-x_origin_pipe.data_in"]');
      const dst = document.querySelector('[data-testid="trace-view"]');
      const dt = new DataTransfer();
      src.dispatchEvent(new DragEvent("dragstart", { bubbles: true, cancelable: true, dataTransfer: dt }));
      dst.dispatchEvent(new DragEvent("dragenter", { bubbles: true, cancelable: true, dataTransfer: dt }));
      dst.dispatchEvent(new DragEvent("dragover", { bubbles: true, cancelable: true, dataTransfer: dt }));
      dst.dispatchEvent(new DragEvent("drop", { bubbles: true, cancelable: true, dataTransfer: dt }));
      src.dispatchEvent(new DragEvent("dragend", { bubbles: true, cancelable: true, dataTransfer: dt }));
    `);
    await cdp.waitForSelector('[data-testid="trace-row-x_origin_pipe.data_in"]', 5000);
    // Restore hex radix for clean screenshot
    await cdp.evalJs(`
      const row = document.querySelector('[data-testid="trace-row-x_origin_pipe.data_in"]');
      const rect = row.getBoundingClientRect();
      row.dispatchEvent(new MouseEvent("contextmenu", {
        bubbles: true, cancelable: true, clientX: rect.left + 40, clientY: rect.top + 10
      }));
    `);
    await cdp.waitForSelector('[data-testid="ctx-radix-hex"]', 5000);
    await cdp.clickTestId("ctx-radix-hex");
    console.log("[e2e] 4/7 Real DOM Drag-and-Drop (DesignTree -> TraceView) verified");

    // 5. Open Coverage, UPF Power, SVA Assertions, Diagnostics panels
    await cdp.clickTestId("tb-panel-coverage");
    await cdp.waitForSelector('[data-testid="coverage-panel"]', 5000);
    const covLineText = await cdp.evalJs(
      `return document.querySelector('[data-testid="cov-metric-line"]')?.textContent ?? "";`,
    );
    assert(covLineText.includes("%"), `Coverage line metric missing %: ${covLineText}`);

    await cdp.clickTestId("tb-panel-power");
    await cdp.waitForSelector('[data-testid="power-panel"]', 5000);

    await cdp.clickTestId("tb-panel-assertions");
    await cdp.waitForSelector('[data-testid="assertions-panel"]', 5000);

    await cdp.clickTestId("tb-panel-diagnostics");
    await cdp.waitForSelector('[data-testid="diagnostics-panel"]', 5000);
    console.log("[e2e] 5/7 Coverage, UPF Power, SVA Assertions & Diagnostics panels verified");

    // 6. Real Force/Release & Breakpoint roundtrip against live svpp-studio host
    await cdp.clickTestId("tb-breakpoints");
    await cdp.waitForSelector('[data-testid="breakpoints-panel"]', 5000);

    // Add time breakpoint @25 -> verify row -> delete
    await cdp.setInputValue("bp-kind-select", "time");
    await cdp.setInputValue("bp-time-input", "25");
    await cdp.clickTestId("bp-add-submit");
    await cdp.waitForSelector('[data-testid="bp-row-1"]', 5000);

    // Verify backend actually persisted breakpoint via live HTTP RPC
    const bpResp = await fetch(`${baseUrl}/rpc/breakpoints`, {
      method: "POST",
      headers: { "Content-Type": "application/json" },
      body: JSON.stringify({}),
    });
    const bpJson = await bpResp.json();
    assert(
      Array.isArray(bpJson.breakpoints) && bpJson.breakpoints.some((b) => b.kind === "time" && b.time === 25),
      `Host /rpc/breakpoints missing @25 breakpoint: ${JSON.stringify(bpJson)}`,
    );

    // Toggle & delete breakpoint
    await cdp.clickTestId("bp-toggle-1");
    await sleep(100);
    await cdp.clickTestId("bp-delete-1");
    await cdp.waitForCondition(
      "breakpoint deleted",
      `return !document.querySelector('[data-testid="bp-row-1"]');`,
    );

    // Apply live Force on `x_origin_pipe.data_in` = 8'hAA -> verify active force -> Release
    await cdp.setInputValue("bp-force-signal", "x_origin_pipe.data_in");
    await cdp.setInputValue("bp-force-value", "8'hAA");
    await cdp.clickTestId("bp-force-apply");
    await cdp.waitForSelector('[data-testid="active-force-x_origin_pipe.data_in"]', 5000);

    // Confirm live kernel summary reports forced_count == 1
    const sumResp = await fetch(`${baseUrl}/rpc/get_workspace_summary`, {
      method: "POST",
      headers: { "Content-Type": "application/json" },
      body: "{}",
    });
    const sumJson = await sumResp.json();
    assert(sumJson.sim_control?.forced_count === 1, `Expected forced_count=1, got ${sumJson.sim_control?.forced_count}`);

    // Release force
    await cdp.clickTestId("release-force-x_origin_pipe.data_in");
    await cdp.waitForCondition(
      "active force released",
      `return !document.querySelector('[data-testid="active-force-x_origin_pipe.data_in"]');`,
    );
    const sumResp2 = await fetch(`${baseUrl}/rpc/get_workspace_summary`, {
      method: "POST",
      headers: { "Content-Type": "application/json" },
      body: "{}",
    });
    const sumJson2 = await sumResp2.json();
    assert(sumJson2.sim_control?.forced_count === 0, `Expected forced_count=0 after release, got ${sumJson2.sim_control?.forced_count}`);
    console.log("[e2e] 6/7 Live Force/Release & Breakpoint roundtrip against C++23 kernel verified");

    // 7. Capture optional clean final screenshot (showing Coverage panel + TraceView + DesignTree)
    if (args.screenshot) {
      await cdp.clickTestId("tb-panel-coverage");
      await cdp.waitForSelector('[data-testid="coverage-panel"]', 5000);
      await sleep(250);
      const shot = await cdp.send("Page.captureScreenshot", { format: "png" });
      mkdirSync(path.dirname(args.screenshot), { recursive: true });
      writeFileSync(args.screenshot, Buffer.from(shot.data, "base64"));
      console.log(`[e2e] Saved screenshot to ${args.screenshot}`);
    }

    assert(pageErrors.length === 0, `Uncaught page errors: ${pageErrors.join(" | ")}`);
    assert(consoleErrors.length === 0, `Console errors: ${consoleErrors.join(" | ")}`);
    console.log("[e2e] 7/7 ZERO page errors, ZERO console errors — ALL LAYER 2 CDP CHECKS PASSED!");
  } finally {
    if (cdp) await cdp.close();
    if (chromeProc) chromeProc.kill("SIGTERM");
    hostProc.kill("SIGTERM");
    await sleep(200);
    try {
      rmSync(tmpProfile, { recursive: true, force: true });
    } catch {
      // ignore
    }
  }
}

run().catch((err) => {
  console.error(`[e2e] FAILED: ${err.stack || err.message}`);
  process.exit(1);
});
