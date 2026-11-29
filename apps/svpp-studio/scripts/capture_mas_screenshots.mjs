#!/usr/bin/env node
// =============================================================================
// apps/svpp-studio/scripts/capture_mas_screenshots.mjs
// Storefront Retina (2880x1800, 16:10) Light-Theme Screenshot Generator
// =============================================================================
// Launches a live C++23 `svpp-studio --web` host and drives headless Chromium
// over Chrome DevTools Protocol (1440x900 @ DPR=2 => exact 2880x1800 Retina)
// to capture 4 Graphite Mono Light screenshots (matching the SV++ logo, with
// svAgent hidden by default so svTree, svWave, svSource, svCone, and svCov get
// full workspace focus):
//   1. 01_svpp_workbench_light.png — Light workbench: svTree, svWave, svSource & svCone
//   2. 02_svwave_cursors_light.png — Light focused svWave + svSource: zoomed trace,
//                                    C1/C2 cursors, Δt + freq, marker M1, 1ns timescale
//   3. 03_svtree_svcone_light.png  — Light svTree hierarchy + signals, svWave & svCone DAG
//   4. 04_svcov_svdebug_light.png  — Light svCov (Coverage & UCIS), svDebug & unoccluded menu
//
// Usage:
//   node apps/svpp-studio/scripts/capture_mas_screenshots.mjs \
//     --bin out/build/release/apps/svpp-studio/host/svpp-studio \
//     --out-dir out/dist/macos/screenshots
// =============================================================================

import { spawn } from "node:child_process";
import { mkdirSync, rmSync, writeFileSync } from "node:fs";
import net from "node:net";
import os from "node:os";
import path from "node:path";
import process from "node:process";
import { fileURLToPath } from "node:url";
import { assert, CdpClient, sleep } from "./e2e/cdp_client.mjs";
import { assertNoOrphanedDropzones } from "./e2e/layout_audit.mjs";
import { decodePng } from "./e2e/visual_regression.mjs";
import { findChromeBinary, findDistDir, findStudioBinary } from "./e2e_browser_test.mjs";

const __dirname = path.dirname(fileURLToPath(import.meta.url));
const STUDIO_DIR = path.resolve(__dirname, "..");
const REPO_ROOT = path.resolve(STUDIO_DIR, "../..");

const VIEWPORT_W = 1440;
const VIEWPORT_H = 900;
const DEVICE_SCALE = 2;
const EXPECTED_PNG_W = VIEWPORT_W * DEVICE_SCALE; // 2880
const EXPECTED_PNG_H = VIEWPORT_H * DEVICE_SCALE; // 1800

function usage() {
  console.log(`Usage: node apps/svpp-studio/scripts/capture_mas_screenshots.mjs [options]

Options:
  --bin <path> | --host-bin <path>   Explicit path to svpp-studio binary
  --dist <dir>                       Explicit path to built apps/svpp-studio/dist
  --out-dir <dir>                    Output directory (default: out/dist/macos/screenshots)
  -h, --help                         Show this help`);
}

export function parseArgs(argv) {
  const out = {
    hostBin: null,
    distDir: null,
    outDir: path.join(REPO_ROOT, "out/dist/macos/screenshots"),
    help: false,
  };
  for (let i = 2; i < argv.length; ++i) {
    const a = argv[i];
    if ((a === "--bin" || a === "--host-bin") && argv[i + 1]) {
      out.hostBin = path.resolve(argv[++i]);
    } else if (a === "--dist" && argv[i + 1]) {
      out.distDir = path.resolve(argv[++i]);
    } else if (a === "--out-dir" && argv[i + 1]) {
      out.outDir = path.resolve(argv[++i]);
    } else if (a === "-h" || a === "--help") {
      out.help = true;
    } else {
      throw new Error(`Unknown option: ${a}`);
    }
  }
  return out;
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

async function waitForHttp(url, timeoutMs = 15000) {
  const deadline = Date.now() + timeoutMs;
  let lastErr = null;
  while (Date.now() < deadline) {
    try {
      const res = await fetch(url);
      if (res.ok) return res;
      lastErr = new Error(`HTTP ${res.status}`);
    } catch (err) {
      lastErr = err;
    }
    await sleep(120);
  }
  throw new Error(`Timed out waiting for ${url}: ${lastErr}`);
}

async function openMenu(cdp, label) {
  const triggerSel = `[data-testid="menu-trigger-${label}"]`;
  await cdp.assertUnoccluded(triggerSel);
  await cdp.realClick(triggerSel);
  const dropSel = await cdp.waitForAnySelector(
    [`[data-testid="menu-dropdown-${label}"]`, '[data-testid="portal-menu"]', ".menu-pop"],
    4000,
  );
  await cdp.assertUnoccludedMenuItems(dropSel);
  return dropSel;
}

async function clickMenuItem(cdp, label, textSubstring) {
  const dropSel = await openMenu(cdp, label);
  const targetSel = await cdp.evalJs(`
    const menu = document.querySelector(${JSON.stringify(dropSel)});
    if (!menu) return null;
    const items = Array.from(menu.querySelectorAll('[role="menuitem"], button'));
    const hit = items.find((el) => !el.disabled && (el.textContent || "").includes(${JSON.stringify(textSubstring)}));
    if (!hit) return null;
    hit.setAttribute("data-mas-menu-item", "1");
    return '[data-mas-menu-item="1"]';
  `);
  assert(targetSel, `Menu "${label}" item matching "${textSubstring}" not found`);
  await cdp.assertUnoccluded(targetSel);
  await cdp.realClick(targetSel);
  await cdp.evalJs(`
    document.querySelectorAll('[data-mas-menu-item]').forEach((el) => el.removeAttribute('data-mas-menu-item'));
  `);
  await sleep(140);
}

async function dismissToastIfAny(cdp) {
  await cdp.evalJs(`
    const closeBtn = document.querySelector(".banner button");
    if (closeBtn) closeBtn.click();
  `);
}

async function clickDockTab(cdp, panelKey) {
  await cdp.evalJs(`
    if (window.__SVPP_STUDIO__?.dispatch) {
      await window.__SVPP_STUDIO__.dispatch("openPanel", { panel: ${JSON.stringify(panelKey)} });
    }
  `);
  await sleep(180);
}

async function saveRetinaShot(cdp, outDir, filename, caption, records) {
  await sleep(220);
  await assertNoOrphanedDropzones(cdp, filename);
  // Enforce Light theme + svAgent closed invariant on every storefront screenshot
  const guard = await cdp.evalJs(`
    return {
      theme: document.documentElement.dataset.theme || "",
      hasSvAgent: !!document.querySelector('[data-testid="proposals-copilot"]'),
    };
  `);
  assert(
    guard.theme === "graphite-mono-light",
    `${filename}: storefront screenshots must use graphite-mono-light, got "${guard.theme}"`,
  );
  assert(!guard.hasSvAgent, `${filename}: svAgent must stay hidden in default storefront screenshots`);

  const png = await cdp.captureScreenshotPng();
  const decoded = decodePng(png);
  assert(
    decoded.width === EXPECTED_PNG_W && decoded.height === EXPECTED_PNG_H,
    `${filename}: expected exact ${EXPECTED_PNG_W}x${EXPECTED_PNG_H} Retina PNG, got ${decoded.width}x${decoded.height}`,
  );
  const filePath = path.join(outDir, filename);
  writeFileSync(filePath, png);
  const entry = {
    filename,
    filePath,
    caption,
    width: decoded.width,
    height: decoded.height,
    bytes: png.length,
  };
  records.push(entry);
  console.log(`[mas-shots] Captured ${filename} (${decoded.width}x${decoded.height}, ${(png.length / 1024).toFixed(1)} KB)`);
  return entry;
}

async function main() {
  const args = parseArgs(process.argv);
  if (args.help) {
    usage();
    return;
  }

  const hostBin = findStudioBinary(args.hostBin);
  const distDir = findDistDir(args.distDir);
  const chromeBin = findChromeBinary();

  mkdirSync(args.outDir, { recursive: true });
  console.log(`[mas-shots] Host binary : ${hostBin}`);
  console.log(`[mas-shots] Dist bundle : ${distDir}`);
  console.log(`[mas-shots] Output dir  : ${args.outDir}`);

  const hostPort = await getFreePort();
  const cdpPort = await getFreePort();
  const tmpProfile = path.join(os.tmpdir(), `svpp-mas-shots-${process.pid}-${Date.now()}`);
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

  let chromeProc = null;
  let cdp = null;

  try {
    const baseUrl = `http://127.0.0.1:${hostPort}`;
    await waitForHttp(`${baseUrl}/ui/state`, 15000);

    chromeProc = spawn(
      chromeBin,
      [
        "--headless=new",
        "--no-first-run",
        "--no-default-browser-check",
        "--disable-background-timer-throttling",
        "--disable-renderer-backgrounding",
        "--disable-backgrounding-occluded-windows",
        `--window-size=${VIEWPORT_W},${VIEWPORT_H}`,
        `--remote-debugging-port=${cdpPort}`,
        `--user-data-dir=${tmpProfile}`,
        "about:blank",
      ],
      { stdio: ["ignore", "pipe", "pipe"] },
    );

    const listRes = await waitForHttp(`http://127.0.0.1:${cdpPort}/json/list`, 15000);
    const targets = await listRes.json();
    const pageTarget = targets.find((t) => t.type === "page" && t.webSocketDebuggerUrl) ?? targets[0];
    assert(pageTarget?.webSocketDebuggerUrl, "No CDP page target found");

    cdp = new CdpClient(pageTarget.webSocketDebuggerUrl);
    await cdp.connect();

    const pageErrors = [];
    const consoleErrors = [];
    await cdp.send("Page.enable");
    await cdp.send("Runtime.enable");
    await cdp.setViewport(VIEWPORT_W, VIEWPORT_H, DEVICE_SCALE);

    cdp.on("Runtime.exceptionThrown", (params) => {
      pageErrors.push(
        params.exceptionDetails?.exception?.description ||
          params.exceptionDetails?.text ||
          "uncaught exception",
      );
    });
    cdp.on("Runtime.consoleAPICalled", (params) => {
      if (params.type === "error") {
        const text = (params.args ?? []).map((a) => a.value ?? a.description ?? "").join(" ");
        if (!text.includes("11434") && !text.includes("favicon")) {
          consoleErrors.push(text);
        }
      }
    });

    await cdp.send("Page.navigate", { url: `${baseUrl}/` });
    await cdp.waitForSelector('[data-testid="dockview-workspace"]', 15000);
    await cdp.waitForSelector('[data-testid="design-hierarchy-tree"]', 10000);
    await cdp.waitForSelector('[data-testid="design-signals-table"]', 10000);
    await cdp.waitForSelector('[data-testid="trace-view"]', 10000);
    await cdp.waitForSelector('[data-testid="trace-row-x_origin_pipe.data_in"]', 10000);
    await sleep(300);

    const records = [];

    // Ensure Graphite Mono Light theme matches the SV++ Light logo on all shots
    await cdp.selectOption('[data-testid="theme-switcher"]', "graphite-mono-light");
    await sleep(160);

    // -------------------------------------------------------------------------
    // Shot 2 (captured first so no X-Origin annotation chip leaks from Shot 1):
    // 02_svwave_cursors_light.png
    // Full-height Light svWave on the multi-domain UPF SoC waveform (soc_lp.fst +
    // soc_lp.svppw) highlighting the new svWave diagram features: nested signal
    // groups/subgroups, Reference Clock edge arrowheads + Tock cycle ruler,
    // signal-to-signal relation arrows with latency pills, dead-zone time fold,
    // C1/C2 cursors, named markers, and dedicated EDA vertical/horizontal scrollbars.
    // -------------------------------------------------------------------------
    const socLpFst = path.join(REPO_ROOT, "examples/upf_soc_power_domains/soc_lp.fst");
    const openSocRes = await fetch(`${baseUrl}/api/rpc`, {
      method: "POST",
      headers: { "Content-Type": "application/json" },
      body: JSON.stringify({ method: "load_file", args: { path: socLpFst } }),
    });
    assert(openSocRes.ok, `load_file soc_lp.fst failed: HTTP ${openSocRes.status}`);
    await cdp.send("Page.navigate", { url: `${baseUrl}/` });
    await cdp.waitForSelector('[data-testid="dockview-workspace"]', 15000);
    await cdp.waitForSelector('[data-testid="trace-view"]', 10000);
    await cdp.selectOption('[data-testid="theme-switcher"]', "graphite-mono-light");
    await sleep(360);
    // Toggle bottom panel closed so full-height svWave showcases all nested groups,
    // signal-to-signal relation arrows, ref-clock arrowheads, time fold, and vertical scrollbar.
    const bottomToggle = '[data-testid="tb-toggle-bottom"]';
    if (await cdp.evalJs(`return document.querySelector(${JSON.stringify(bottomToggle)})?.getAttribute("aria-pressed") === "true";`)) {
      await cdp.realClick(bottomToggle);
      await sleep(240);
    }
    // Add one clean dead-zone fold in the quiet gap [200, 230] (between M4@170 and M5@240)
    await fetch(`${baseUrl}/api/rpc`, {
      method: "POST",
      headers: { "Content-Type": "application/json" },
      body: JSON.stringify({
        method: "apply_wave_diagram",
        args: {
          op: "merge",
          timeFolds: [{ id: "shot-fold-idle", tStart: 200, tEnd: 230, label: "idle" }],
        },
      }),
    });
    await sleep(260);
    await dismissToastIfAny(cdp);
    await sleep(200);
    await saveRetinaShot(
      cdp,
      args.outDir,
      "02_svwave_cursors_light.png",
      "SV++ svWave — Nested Signal Groups, Reference Clock Ruler, Relation Arrows, Time Folding & EDA Scrollbars (2880x1800)",
      records,
    );
    // Restore bottom panel and reload X-Origin Pipeline demo for Shot 1
    if (await cdp.evalJs(`return document.querySelector(${JSON.stringify(bottomToggle)})?.getAttribute("aria-pressed") === "false";`)) {
      await cdp.realClick(bottomToggle);
      await sleep(200);
    }
    await clickMenuItem(cdp, "Demos", "X-Origin Pipeline Bug");
    await sleep(320);

    // -------------------------------------------------------------------------
    // Shot 1: 01_svpp_workbench_light.png
    // Graphite Mono Light full workbench: svTree, svWave, svSource, and svCone
    // with svAgent hidden so the core debug windows span the full screen.
    // -------------------------------------------------------------------------
    const dataOutRow = '[data-testid="tree-sig-x_origin_pipe.data_out"]';
    if (await cdp.evalJs(`return !!document.querySelector(${JSON.stringify(dataOutRow)});`)) {
      await cdp.realClick(dataOutRow);
      await sleep(100);
    }
    const canvasSel = await cdp.waitForAnySelector(
      ['[data-testid="wave-canvas"]', '[data-testid="trace-view"] canvas'],
      5000,
    );
    const waveBox1 = await cdp.getBox(canvasSel);
    await cdp.realClick({ x: waveBox1.left + waveBox1.width * 0.42, y: waveBox1.top + Math.min(64, waveBox1.height * 0.5) });
    await sleep(120);
    await clickMenuItem(cdp, "Evidence", "Find X-Origin");
    await sleep(360);
    await clickDockTab(cdp, "svSource");
    await dismissToastIfAny(cdp);
    await sleep(180);
    await saveRetinaShot(
      cdp,
      args.outDir,
      "01_svpp_workbench_light.png",
      "SV++ Light Workbench — svTree, svWave, svSource, and svCone on X-Origin Pipeline Bug (2880x1800)",
      records,
    );

    // -------------------------------------------------------------------------
    // Shot 3: 03_svtree_svcone_light.png
    // Light Debug layout on Tri-State Bus Contention highlighting svTree
    // (hierarchy + live 0/1/X/Z values), svWave 4-state tri-state waveform, and
    // svCone causal driver schematic.
    // -------------------------------------------------------------------------
    await clickMenuItem(cdp, "View", "Layout: Debug");
    await sleep(220);
    await clickMenuItem(cdp, "Demos", "Tri-State Bus Contention");
    await sleep(320);
    const busSigRow = '[data-testid="tree-sig-tristate_top.bus"]';
    if (await cdp.evalJs(`return !!document.querySelector(${JSON.stringify(busSigRow)});`)) {
      await cdp.realClick(busSigRow);
      await sleep(120);
      await clickMenuItem(cdp, "Evidence", "Trace Driver Cone");
      await sleep(320);
    }
    const fitSel3 = (await cdp.evalJs(`return !!document.querySelector('[data-testid="wave-zoom-fit"]');`))
      ? '[data-testid="wave-zoom-fit"]'
      : '[data-testid="tb-zoom-fit"]';
    await cdp.realClick(fitSel3);
    await sleep(160);
    await clickDockTab(cdp, "svSource");
    await dismissToastIfAny(cdp);
    await sleep(200);
    await saveRetinaShot(
      cdp,
      args.outDir,
      "03_svtree_svcone_light.png",
      "SV++ svTree & svCone — Tri-State 4-State Bus Contention, Hierarchy, svWave & Causal Cone (2880x1800)",
      records,
    );

    // -------------------------------------------------------------------------
    // Shot 4: 04_svcov_svdebug_light.png
    // Light Debug layout on X-Origin Pipeline highlighting svCov (Coverage & UCIS)
    // and svDebug (Breakpoints & Forces) docked alongside svTree/svWave.
    // -------------------------------------------------------------------------
    await clickMenuItem(cdp, "Demos", "X-Origin Pipeline Bug");
    await sleep(300);
    await clickMenuItem(cdp, "View", "Panel: svDebug");
    await sleep(180);
    await clickMenuItem(cdp, "View", "Panel: svCov");
    await cdp.waitForSelector('[data-testid="coverage-panel"]', 6000);
    await dismissToastIfAny(cdp);
    await sleep(200);
    const evMenuSel = await openMenu(cdp, "Evidence");
    await cdp.assertUnoccludedMenuItems(evMenuSel);
    await saveRetinaShot(
      cdp,
      args.outDir,
      "04_svcov_svdebug_light.png",
      "SV++ svCov & svDebug — Coverage & UCIS, Breakpoints/Forces & Evidence Menu (2880x1800)",
      records,
    );
    await cdp.realKey("Escape");

    assert(pageErrors.length === 0, `Uncaught page errors during capture: ${pageErrors.join(" | ")}`);
    assert(consoleErrors.length === 0, `Console errors during capture: ${consoleErrors.join(" | ")}`);

    const manifest = {
      generatedAt: new Date().toISOString(),
      theme: "graphite-mono-light",
      svAgentHidden: true,
      resolution: `${EXPECTED_PNG_W}x${EXPECTED_PNG_H}`,
      aspectRatio: "16:10 Retina",
      hostBin,
      distDir,
      screenshots: records,
    };
    writeFileSync(path.join(args.outDir, "manifest.json"), JSON.stringify(manifest, null, 2));
    console.log(`[mas-shots] ALL ${records.length}/4 Light-theme Retina 2880x1800 screenshots captured cleanly -> ${args.outDir}`);
  } finally {
    if (cdp) await cdp.close();
    if (chromeProc) chromeProc.kill("SIGTERM");
    hostProc.kill("SIGTERM");
    await sleep(200);
    try {
      rmSync(tmpProfile, { recursive: true, force: true });
    } catch {
      // ignore cleanup errors
    }
  }
}

const isCli = process.argv[1] && path.resolve(process.argv[1]) === fileURLToPath(import.meta.url);
if (isCli) {
  main().catch((err) => {
    console.error(`[mas-shots] FAILED: ${err.message}`);
    process.exit(1);
  });
}
