#!/usr/bin/env node
// =============================================================================
// apps/svpp-studio/scripts/e2e_browser_test.mjs
// SV++ Studio Layer 2 + Layer 3 + Layer 4 Zero-Dependency CDP E2E Suite
// =============================================================================
// Launches live C++23 `svpp-studio --web` and drives headless Chrome/Chromium
// over Chrome DevTools Protocol using ONLY Node.js built-ins + real pointer
// events (`Input.dispatchMouseEvent` / `Input.dispatchKeyEvent`).
//
// Usage:
//   node scripts/e2e_browser_test.mjs [options]
//
// Options:
//   --bin <path> | --host-bin <path>   Explicit path to `svpp-studio` binary
//   --dist <dir>                       Explicit path to built Studio `dist/`
//   --suite <list>                     all (default) or comma list of:
//                                      menubar,explorer,dnd,waveform,layout,workbench,visual
//   --out-dir <dir>                    Output directory for Layer 4 visual PNGs
//   --screenshot <png>                 Capture a single final PNG (legacy flag)
//   --goldens-dir <dir>                Golden PNG directory for Layer 4 diff
//   --check-goldens                    Fail if captured PNGs diverge from goldens
//   --update-goldens                   Write/overwrite golden PNGs from captures
//   --json-report <path>               Write structured JSON report
//   --continue-on-failure              Run all selected suites and report all errors
// =============================================================================

import { execFileSync, spawn } from "node:child_process";
import { existsSync, mkdirSync, readdirSync, rmSync, statSync, writeFileSync } from "node:fs";
import net from "node:net";
import os from "node:os";
import path from "node:path";
import process from "node:process";
import { fileURLToPath } from "node:url";
import { assert, CdpClient, sleep } from "./e2e/cdp_client.mjs";
import {
  runComplexWorkflowsSuite,
  runGuiCliParitySuite,
  runModelBasedFuzzSuite,
  runPhase3LiveCliAndOverlaysSuite,
  runStreamingSseCopilotSuite,
} from "./e2e/complex_ops.mjs";
import {
  FEATURE_COVERAGE_MATRIX,
  runDndSuite,
  runExplorerSuite,
  runMenuBarSuite,
  runWaveformCanvasSuite,
  runWorkbenchSuite,
} from "./e2e/feature_matrix.mjs";
import { assertNoOrphanedDropzones, runThemeAndViewportSweep } from "./e2e/layout_audit.mjs";
import { captureCanonicalStates } from "./e2e/visual_regression.mjs";

const __dirname = path.dirname(fileURLToPath(import.meta.url));
const STUDIO_DIR = path.resolve(__dirname, "..");
const REPO_ROOT = path.resolve(STUDIO_DIR, "../..");

export function parseArgs(argv) {
  const out = {
    hostBin: null,
    distDir: null,
    suites: ["menubar", "explorer", "dnd", "waveform", "layout", "workbench"],
    explicitSuite: false,
    outDir: null,
    screenshot: null,
    goldensDir: null,
    checkGoldens: false,
    updateGoldens: false,
    jsonReport: null,
    continueOnFailure: false,
    fuzzSeed: 20261129,
    fuzzSteps: 32,
  };
  for (let i = 2; i < argv.length; ++i) {
    const a = argv[i];
    if ((a === "--bin" || a === "--host-bin") && argv[i + 1]) {
      out.hostBin = path.resolve(argv[++i]);
    } else if (a === "--dist" && argv[i + 1]) {
      out.distDir = path.resolve(argv[++i]);
    } else if (a === "--suite" && argv[i + 1]) {
      const raw = argv[++i].trim();
      out.explicitSuite = true;
      if (raw === "all") {
        out.suites = [
          "menubar",
          "explorer",
          "dnd",
          "waveform",
          "layout",
          "workbench",
          "complex",
          "sse",
          "fuzz",
          "parity",
          "phase3",
          "visual",
        ];
      } else {
        out.suites = raw
          .split(",")
          .map((s) => s.trim().toLowerCase())
          .filter(Boolean);
      }
    } else if (a === "--out-dir" && argv[i + 1]) {
      out.outDir = path.resolve(argv[++i]);
    } else if (a === "--screenshot" && argv[i + 1]) {
      out.screenshot = path.resolve(argv[++i]);
    } else if (a === "--goldens-dir" && argv[i + 1]) {
      out.goldensDir = path.resolve(argv[++i]);
    } else if (a === "--check-goldens") {
      out.checkGoldens = true;
    } else if (a === "--update-goldens") {
      out.updateGoldens = true;
    } else if (a === "--json-report" && argv[i + 1]) {
      out.jsonReport = path.resolve(argv[++i]);
    } else if (a === "--continue-on-failure") {
      out.continueOnFailure = true;
    } else if (a === "--fuzz-seed" && argv[i + 1]) {
      out.fuzzSeed = Number.parseInt(argv[++i], 10) || 20261129;
    } else if (a === "--fuzz-steps" && argv[i + 1]) {
      out.fuzzSteps = Math.max(1, Number.parseInt(argv[++i], 10) || 32);
    }
  }
  if ((out.outDir || out.checkGoldens || out.updateGoldens) && !out.suites.includes("visual")) {
    out.suites.push("visual");
  }
  return out;
}

function findGitCommonRoot() {
  try {
    const common = execFileSync("git", ["rev-parse", "--git-common-dir"], {
      cwd: REPO_ROOT,
      encoding: "utf8",
      stdio: ["ignore", "pipe", "ignore"],
    }).trim();
    if (!common) return null;
    return path.resolve(REPO_ROOT, common, "..");
  } catch {
    return null;
  }
}

function isExecutableFile(p) {
  try {
    return existsSync(p) && statSync(p).isFile();
  } catch {
    return false;
  }
}

export function findStudioBinary(explicitPath) {
  if (explicitPath) {
    if (isExecutableFile(explicitPath)) return explicitPath;
    // Handle common shorthand `.../apps/svpp-studio/svpp-studio` -> `.../apps/svpp-studio/host/svpp-studio`
    const altHost = path.join(path.dirname(explicitPath), "host", path.basename(explicitPath));
    if (isExecutableFile(altHost)) return altHost;
    const altInDir = path.join(explicitPath, "host", "svpp-studio");
    if (isExecutableFile(altInDir)) return altInDir;
    throw new Error(`Explicit svpp-studio binary not found: ${explicitPath} (also checked ${altHost})`);
  }

  const roots = [REPO_ROOT];
  const commonRoot = findGitCommonRoot();
  if (commonRoot && commonRoot !== REPO_ROOT) roots.push(commonRoot);

  const candidates = [];
  for (const root of roots) {
    candidates.push(
      path.join(root, "out/build/release/apps/svpp-studio/host/svpp-studio"),
      path.join(root, "out/build/dev/apps/svpp-studio/host/svpp-studio"),
      path.join(root, "out/build/release/apps/svpp-studio/svpp-studio"),
      path.join(root, "out/build/dev/apps/svpp-studio/svpp-studio"),
      path.join(root, "build/dev/apps/svpp-studio/host/svpp-studio"),
    );
  }
  const found = candidates.filter((c) => isExecutableFile(c));
  if (found.length > 0) {
    found.sort((a, b) => statSync(b).mtimeMs - statSync(a).mtimeMs);
    return found[0];
  }
  throw new Error(`Unable to locate svpp-studio binary. Checked:\n${candidates.join("\n")}`);
}

export function findDistDir(explicitDir) {
  if (explicitDir && existsSync(path.join(explicitDir, "index.html"))) {
    return explicitDir;
  }
  const localDist = path.join(STUDIO_DIR, "dist");
  if (existsSync(path.join(localDist, "index.html"))) return localDist;
  const commonRoot = findGitCommonRoot();
  if (commonRoot) {
    const parentDist = path.join(commonRoot, "apps/svpp-studio/dist");
    if (existsSync(path.join(parentDist, "index.html"))) return parentDist;
  }
  throw new Error(`Built Studio UI missing at ${localDist}/index.html — run 'npm run build' first.`);
}

function findPlaywrightHeadlessShells() {
  const cacheDir = path.join(os.homedir(), "Library/Caches/ms-playwright");
  if (!existsSync(cacheDir)) return [];
  const matches = [];
  try {
    for (const entry of readdirSync(cacheDir)) {
      if (!entry.startsWith("chromium_headless_shell-")) continue;
      const base = path.join(cacheDir, entry);
      for (const sub of ["chrome-headless-shell-mac-arm64", "chrome-headless-shell-mac-x64", "chrome-linux"]) {
        const bin = path.join(base, sub, "chrome-headless-shell");
        if (existsSync(bin)) matches.push(bin);
      }
    }
  } catch {
    // ignore unreadable cache dir
  }
  return matches.sort().reverse();
}

export function findChromeBinary() {
  const candidates = [
    process.env.SVPP_CHROME_BIN,
    // Prefer chrome-headless-shell on macOS: avoids full-Chrome --headless=new 5s compositor stalls
    ...findPlaywrightHeadlessShells(),
    "/Applications/Google Chrome.app/Contents/MacOS/Google Chrome",
    "/Applications/Chromium.app/Contents/MacOS/Chromium",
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

async function main() {
  const args = parseArgs(process.argv);
  const hostBin = findStudioBinary(args.hostBin);
  const distDir = findDistDir(args.distDir);
  const chromeBin = findChromeBinary();

  console.log(`[e2e] Host binary : ${hostBin}`);
  console.log(`[e2e] Dist bundle : ${distDir}`);
  console.log(`[e2e] Suites      : ${args.suites.join(", ")} (${FEATURE_COVERAGE_MATRIX.length} mapped features)`);

  const hostPort = await getFreePort();
  const cdpPort = await getFreePort();
  const tmpProfile = path.join(os.tmpdir(), `svpp-cdp-e2e-${process.pid}-${Date.now()}`);
  const bridgeDir = path.join(tmpProfile, "bridge");
  mkdirSync(bridgeDir, { recursive: true });

  const hostLogs = [];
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
        "--no-first-run",
        "--no-default-browser-check",
        "--disable-background-timer-throttling",
        "--disable-renderer-backgrounding",
        "--disable-backgrounding-occluded-windows",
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
    await cdp.enableDragInterception();
    await cdp.setViewport(1440, 900, 2);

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

    // Boot Studio & wait for core workbench surfaces
    await cdp.send("Page.navigate", { url: `${baseUrl}/` });
    await cdp.waitForSelector('[data-testid="dockview-workspace"]', 15000);
    await cdp.waitForSelector('[data-testid="design-tree"]', 10000);
    await cdp.waitForSelector('[data-testid="trace-view"]', 10000);
    await cdp.waitForSelector('[data-testid="trace-row-x_origin_pipe.data_in"]', 10000);
    await assertNoOrphanedDropzones(cdp, "initial boot");
    console.log("[e2e] Boot verified: Dockview + DesignTree + TraceView ready");

    const suiteRunners = {
      menubar: () => runMenuBarSuite(cdp),
      explorer: () => runExplorerSuite(cdp),
      dnd: () => runDndSuite(cdp),
      waveform: () => runWaveformCanvasSuite(cdp, baseUrl),
      layout: () => runThemeAndViewportSweep(cdp, { continueOnFailure: args.continueOnFailure }),
      workbench: () => runWorkbenchSuite(cdp, baseUrl),
      complex: () => runComplexWorkflowsSuite(cdp),
      sse: () => runStreamingSseCopilotSuite({ hostBin, distDir, chromeBin }),
      fuzz: () => runModelBasedFuzzSuite(cdp, { seed: args.fuzzSeed, steps: args.fuzzSteps }),
      parity: () => runGuiCliParitySuite(cdp, { baseUrl, hostBin, repoRoot: REPO_ROOT }),
      phase3: () => runPhase3LiveCliAndOverlaysSuite(cdp, { baseUrl, hostBin, repoRoot: REPO_ROOT }),
      visual: () => {
        const outDir = args.outDir || path.join(REPO_ROOT, "out/visual-e2e");
        const goldensDir = args.goldensDir || path.join(STUDIO_DIR, "testdata/visual-goldens");
        return captureCanonicalStates(cdp, outDir, {
          goldensDir,
          checkGoldens: args.checkGoldens,
          updateGoldens: args.updateGoldens,
        });
      },
    };

    const results = [];
    const failures = [];

    for (const name of args.suites) {
      const fn = suiteRunners[name];
      if (!fn) {
        throw new Error(`Unknown --suite "${name}". Valid: ${Object.keys(suiteRunners).join(", ")}`);
      }
      const t0 = Date.now();
      try {
        const detail = await fn();
        const elapsedMs = Date.now() - t0;
        // For layout sweep with continueOnFailure, check detail.ok
        if (detail && detail.ok === false && Array.isArray(detail.failures) && detail.failures.length > 0) {
          const msg = detail.failures.map((f) => `${f.name}: ${f.error}`).join("\n  ");
          results.push({ suite: name, ok: false, elapsedMs, detail, error: msg });
          failures.push({ suite: name, error: msg });
          console.error(`[e2e] FAIL  ${name} (${elapsedMs}ms):\n  ${msg}`);
          if (!args.continueOnFailure) break;
        } else {
          results.push({ suite: name, ok: true, elapsedMs, detail });
          console.log(`[e2e] PASS  ${name} (${elapsedMs}ms) ${JSON.stringify(detail ?? {})}`);
        }
      } catch (err) {
        const elapsedMs = Date.now() - t0;
        results.push({ suite: name, ok: false, elapsedMs, error: err.message });
        failures.push({ suite: name, error: err.message });
        console.error(`[e2e] FAIL  ${name} (${elapsedMs}ms): ${err.message}`);
        if (!args.continueOnFailure) break;
        // Cleanly dismiss any lingering menus/popovers and restore baseline theme/viewport before next suite
        try {
          await cdp.realKey("Escape");
          await sleep(60);
          await cdp.realKey("Escape");
          await sleep(60);
          await cdp.setViewport(1440, 900, 2);
        } catch {
          // ignore recovery error; next suite will report cleanly
        }
      }
    }

    if (args.screenshot) {
      await sleep(180);
      const png = await cdp.captureScreenshotPng();
      mkdirSync(path.dirname(args.screenshot), { recursive: true });
      writeFileSync(args.screenshot, png);
      console.log(`[e2e] Saved screenshot -> ${args.screenshot}`);
    }

    if (pageErrors.length > 0) {
      failures.push({ suite: "runtime", error: `Uncaught page errors: ${pageErrors.join(" | ")}` });
    }
    if (consoleErrors.length > 0) {
      failures.push({ suite: "runtime", error: `Console errors: ${consoleErrors.join(" | ")}` });
    }

    const report = {
      ok: failures.length === 0,
      hostBin,
      distDir,
      mappedFeatureCount: FEATURE_COVERAGE_MATRIX.length,
      suitesRun: results.length,
      suitesPassed: results.filter((r) => r.ok).length,
      pageErrors,
      consoleErrors,
      results,
      failures,
    };

    if (args.jsonReport) {
      mkdirSync(path.dirname(args.jsonReport), { recursive: true });
      writeFileSync(args.jsonReport, JSON.stringify(report, null, 2));
    }

    if (!report.ok) {
      const summary = failures.map((f) => `[${f.suite}] ${f.error}`).join("\n");
      throw new Error(`${failures.length} failure(s):\n${summary}`);
    }

    console.log(
      `[e2e] ALL PASS (${report.suitesPassed}/${report.suitesRun} suites, ${report.mappedFeatureCount} mapped features, 0 page errors, 0 console errors)`,
    );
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

const isCli = process.argv[1] && path.resolve(process.argv[1]) === fileURLToPath(import.meta.url);
if (isCli) {
  main().catch((err) => {
    console.error(`[e2e] FAILED: ${err.message}`);
    process.exit(1);
  });
}
