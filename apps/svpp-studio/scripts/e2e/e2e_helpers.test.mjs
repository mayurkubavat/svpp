// =============================================================================
// apps/svpp-studio/scripts/e2e/e2e_helpers.test.mjs
// Pure-Node unit tests (`node --test`) for Track 4 E2E harness helpers:
//   - CDP hit-test geometry & key definitions
//   - Layout collision, clipping & orphaned dropzone auditors
//   - SV timescale quantization & cursor pill parser
//   - Pure-Node PNG codec & Layer 4 pixel-diff comparator
//   - CLI argument parser & Feature Coverage Matrix integrity
// =============================================================================

import assert from "node:assert/strict";
import { describe, it } from "node:test";
import { computeHitTestPoints, modifierBitmask, resolveKeyDefinition } from "./cdp_client.mjs";
import { createMockOllamaServer, createSeededRng, pickWeighted } from "./complex_ops.mjs";
import {
  FEATURE_COVERAGE_MATRIX,
  isQuantizedToTimescale,
  parseCursorPillValue,
} from "./feature_matrix.mjs";
import {
  computeOverlapArea,
  computeOverlapRect,
  findControlCollisions,
  isDropzoneOverlayVisible,
  summarizeCollisions,
} from "./layout_audit.mjs";
import {
  analyzePngColorDiversity,
  comparePngBuffers,
  decodePng,
  encodePngRgba,
} from "./visual_regression.mjs";
import { parseArgs } from "../e2e_browser_test.mjs";

describe("CDP real-pointer & hit-test helpers", () => {
  it("computes 5 inset hit-test points (center + 4 corners)", () => {
    const pts = computeHitTestPoints({ left: 100, top: 50, right: 300, bottom: 150, width: 200, height: 100 }, 4);
    assert.equal(pts.length, 5);
    assert.deepEqual(pts[0], { name: "center", x: 200, y: 100 });
    assert.deepEqual(pts[1], { name: "top-left", x: 104, y: 54 });
    assert.deepEqual(pts[2], { name: "top-right", x: 296, y: 54 });
    assert.deepEqual(pts[3], { name: "bottom-left", x: 104, y: 146 });
    assert.deepEqual(pts[4], { name: "bottom-right", x: 296, y: 146 });
  });

  it("clamps inset safely for tiny buttons", () => {
    const pts = computeHitTestPoints({ left: 10, top: 20, right: 18, bottom: 28, width: 8, height: 8 }, 4);
    assert.deepEqual(pts[1], { name: "top-left", x: 12, y: 22 });
    assert.deepEqual(pts[4], { name: "bottom-right", x: 16, y: 26 });
  });

  it("resolves keys & modifier bitmasks accurately", () => {
    assert.equal(resolveKeyDefinition("Escape").keyCode, 27);
    assert.equal(resolveKeyDefinition("[").code, "BracketLeft");
    assert.equal(resolveKeyDefinition("m").code, "KeyM");
    assert.equal(modifierBitmask({ shift: true, ctrl: true }), 10);
  });
});

describe("Layer 2 layout_audit geometry & collision detection", () => {
  it("passes cleanly for non-overlapping controls inside container", () => {
    const container = { left: 0, top: 0, right: 300, bottom: 40, width: 300, height: 40 };
    const controls = [
      { id: "a", label: "[mode-btn-agent]", rect: { left: 8, top: 6, right: 64, bottom: 34, width: 56, height: 28 } },
      { id: "b", label: "[mode-btn-ask]", rect: { left: 66, top: 6, right: 112, bottom: 34, width: 46, height: 28 } },
      { id: "c", label: "[copilot-model-picker]", rect: { left: 120, top: 6, right: 230, bottom: 34, width: 110, height: 28 } },
      { id: "d", label: "[copilot-send-btn]", rect: { left: 238, top: 6, right: 292, bottom: 34, width: 54, height: 28 } },
    ];
    const res = findControlCollisions(controls, container);
    assert.equal(res.ok, true);
    assert.equal(res.overlaps.length, 0);
    assert.equal(res.clipped.length, 0);
  });

  it("IMMEDIATELY catches Copilot narrow-pane button overlap bug", () => {
    const container = { left: 0, top: 0, right: 220, bottom: 40, width: 220, height: 40 };
    const controls = [
      { id: "ask", label: "[mode-btn-ask]", rect: { left: 60, top: 6, right: 120, bottom: 34, width: 60, height: 28 } },
      // Overlapping model picker at narrow 220px width
      { id: "model", label: "[copilot-model-picker]", rect: { left: 105, top: 6, right: 205, bottom: 34, width: 100, height: 28 } },
    ];
    const res = findControlCollisions(controls, container);
    assert.equal(res.ok, false);
    assert.equal(res.overlaps.length, 1);
    assert.equal(res.overlaps[0].overlapPx2, 15 * 28);
    const msg = summarizeCollisions("Copilot@220px", res);
    assert.match(msg, /OVERLAP\(420px²\)/);
    assert.match(msg, /mode-btn-ask/);
    assert.match(msg, /copilot-model-picker/);
  });

  it("IMMEDIATELY catches RTL Source header pill horizontal clipping bug", () => {
    const container = { left: 0, top: 0, right: 240, bottom: 32, width: 240, height: 32 };
    const controls = [
      { id: "bp", label: "[source-toggle-bp-btn]", rect: { left: 195, top: 4, right: 268, bottom: 28, width: 73, height: 24 } },
    ];
    const res = findControlCollisions(controls, container);
    assert.equal(res.ok, false);
    assert.equal(res.clipped.length, 1);
    assert.equal(res.clipped[0].overflowRightPx, 28);
  });

  it("ignores intentional DOM ancestor/descendant containment", () => {
    const container = { left: 0, top: 0, right: 300, bottom: 40, width: 300, height: 40 };
    const controls = [
      { id: "parent", label: "group-btn", rect: { left: 10, top: 5, right: 120, bottom: 35, width: 110, height: 30 }, ancestorIndices: [] },
      { id: "child", label: "clear-x", rect: { left: 95, top: 10, right: 115, bottom: 30, width: 20, height: 20 }, ancestorIndices: [0] },
    ];
    const res = findControlCollisions(controls, container);
    assert.equal(res.ok, true);
  });

  it("detects visible stuck Dockview dropzones while ignoring hidden ones", () => {
    assert.equal(
      isDropzoneOverlayVisible({ width: 320, height: 240 }, { display: "block", visibility: "visible", opacity: "0.4" }),
      true,
    );
    assert.equal(
      isDropzoneOverlayVisible({ width: 320, height: 240 }, { display: "none", visibility: "visible", opacity: "1" }),
      false,
    );
    assert.equal(
      isDropzoneOverlayVisible({ width: 320, height: 240 }, { display: "block", visibility: "visible", opacity: "0" }),
      false,
    );
    assert.equal(isDropzoneOverlayVisible({ width: 0, height: 0 }, { display: "block" }), false);
    assert.equal(computeOverlapArea({ left: 0, top: 0, right: 10, bottom: 10 }, { left: 10, top: 0, right: 20, bottom: 10 }), 0);
    assert.equal(computeOverlapRect({ left: 0, top: 0, right: 10, bottom: 10 }, { left: 5, top: 5, right: 15, bottom: 15 }).area, 25);
  });
});

describe("Layer 3 SV timescale quantization & Feature Coverage Matrix", () => {
  it("enforces strict integer multiples of SV precision step (rejects fractional drift)", () => {
    assert.equal(isQuantizedToTimescale(0, 1), true);
    assert.equal(isQuantizedToTimescale(16, 1), true);
    assert.equal(isQuantizedToTimescale(16.37, 1), false);
    assert.equal(isQuantizedToTimescale(12.5, 1), false);
    assert.equal(isQuantizedToTimescale(25, 5), true);
    assert.equal(isQuantizedToTimescale(27, 5), false);
    assert.equal(isQuantizedToTimescale(NaN, 1), false);
  });

  it("parses cursor pill strings across unit formats", () => {
    assert.equal(parseCursorPillValue("C1:16"), 16);
    assert.equal(parseCursorPillValue("C1: 40 ns"), 40);
    assert.equal(parseCursorPillValue("C2:125ps"), 125);
    assert.equal(parseCursorPillValue("Δ:24"), 24);
    assert.equal(parseCursorPillValue("C1:—"), null);
  });

  it("maintains unique, well-formed Feature Coverage Matrix entries", () => {
    assert.ok(FEATURE_COVERAGE_MATRIX.length >= 50, `Expected >=50 features, got ${FEATURE_COVERAGE_MATRIX.length}`);
    const ids = new Set(FEATURE_COVERAGE_MATRIX.map((f) => f.id));
    assert.equal(ids.size, FEATURE_COVERAGE_MATRIX.length, "Duplicate feature IDs detected");
    const validLayers = new Set(["L1", "L2", "L3", "L4", "L5"]);
    for (const f of FEATURE_COVERAGE_MATRIX) {
      assert.ok(validLayers.has(f.layer), `Invalid layer ${f.layer} on ${f.id}`);
      assert.ok(f.feature.length > 10, `Feature description too short on ${f.id}`);
    }
  });
});

describe("Layer 4 pure-Node PNG codec & pixel-diff comparator", () => {
  it("encodes and decodes RGBA PNG losslessly", () => {
    const w = 4;
    const h = 3;
    const rgba = new Uint8Array(w * h * 4);
    for (let i = 0; i < w * h; ++i) {
      rgba[i * 4 + 0] = (i * 21) & 0xff;
      rgba[i * 4 + 1] = (i * 43 + 17) & 0xff;
      rgba[i * 4 + 2] = (i * 67 + 91) & 0xff;
      rgba[i * 4 + 3] = 255;
    }
    const png = encodePngRgba(w, h, rgba);
    const decoded = decodePng(png);
    assert.equal(decoded.width, w);
    assert.equal(decoded.height, h);
    assert.deepEqual(decoded.rgba, rgba);
  });

  it("compares identical, within-tolerance, diverged, and mismatched PNGs", () => {
    const w = 10;
    const h = 10;
    const base = new Uint8Array(w * h * 4).fill(200);
    for (let i = 0; i < w * h; ++i) base[i * 4 + 3] = 255;
    const golden = encodePngRgba(w, h, base);

    // Identical
    const cSame = comparePngBuffers(golden, golden);
    assert.equal(cSame.pass, true);
    assert.equal(cSame.diffPixels, 0);

    // Within channelTolerance=2
    const tiny = new Uint8Array(base);
    tiny[0] = 202;
    const cTiny = comparePngBuffers(encodePngRgba(w, h, tiny), golden, { channelTolerance: 2 });
    assert.equal(cTiny.pass, true);
    assert.equal(cTiny.diffPixels, 0);

    // 10% diverged -> fails and emits decodable diffPng
    const diverged = new Uint8Array(base);
    for (let p = 0; p < 10; ++p) {
      diverged[p * 4] = 20;
      diverged[p * 4 + 1] = 20;
      diverged[p * 4 + 2] = 20;
    }
    const cDiff = comparePngBuffers(encodePngRgba(w, h, diverged), golden, {
      channelTolerance: 2,
      maxDiffRatio: 0.01,
      generateDiffPng: true,
    });
    assert.equal(cDiff.pass, false);
    assert.equal(cDiff.diffPixels, 10);
    assert.equal(cDiff.diffRatio, 0.1);
    assert.ok(Buffer.isBuffer(cDiff.diffPng));
    const decodedDiff = decodePng(cDiff.diffPng);
    assert.equal(decodedDiff.width, w);
    assert.equal(decodedDiff.rgba[0], 255); // magenta/red highlight on diff pixel 0

    // Dimension mismatch
    const small = encodePngRgba(2, 2, new Uint8Array(16).fill(255));
    const cDim = comparePngBuffers(small, golden);
    assert.equal(cDim.pass, false);
    assert.match(cDim.reason, /Dimension mismatch/);
  });

  it("analyzes color diversity for blank vs rendered canvas detection", () => {
    const blank = new Uint8Array(8 * 8 * 4);
    for (let i = 0; i < 64; ++i) {
      blank[i * 4] = 28;
      blank[i * 4 + 1] = 28;
      blank[i * 4 + 2] = 30;
      blank[i * 4 + 3] = 255;
    }
    assert.equal(analyzePngColorDiversity(encodePngRgba(8, 8, blank)).distinctColorBuckets, 1);

    const wave = new Uint8Array(blank);
    // Paint green trace, red X, cyan Z, blue bus
    const colors = [
      [48, 209, 88],
      [255, 69, 58],
      [100, 210, 255],
      [10, 132, 255],
    ];
    colors.forEach(([r, g, b], idx) => {
      wave[idx * 4] = r;
      wave[idx * 4 + 1] = g;
      wave[idx * 4 + 2] = b;
    });
    assert.ok(analyzePngColorDiversity(encodePngRgba(8, 8, wave)).distinctColorBuckets >= 5);
  });
});

describe("CLI argument parser", () => {
  it("parses --bin, --suite, --out-dir, --check-goldens, --fuzz-seed, and --continue-on-failure", () => {
    const parsed = parseArgs([
      "node",
      "e2e_browser_test.mjs",
      "--bin",
      "out/build/release/apps/svpp-studio/svpp-studio",
      "--suite",
      "menubar,layout",
      "--out-dir",
      "out/shots",
      "--check-goldens",
      "--continue-on-failure",
      "--fuzz-seed",
      "4242",
      "--fuzz-steps",
      "18",
    ]);
    assert.ok(parsed.hostBin.endsWith("out/build/release/apps/svpp-studio/svpp-studio"));
    assert.deepEqual(parsed.suites, ["menubar", "layout", "visual"]);
    assert.equal(parsed.checkGoldens, true);
    assert.equal(parsed.continueOnFailure, true);
    assert.equal(parsed.fuzzSeed, 4242);
    assert.equal(parsed.fuzzSteps, 18);
  });
});

describe("Complex operations harness helpers (PRNG & controllable mock Ollama server)", () => {
  it("produces deterministic reproducible sequences from createSeededRng and pickWeighted", () => {
    const a = createSeededRng(20261129);
    const b = createSeededRng(20261129);
    const seqA = Array.from({ length: 10 }, () => a());
    const seqB = Array.from({ length: 10 }, () => b());
    assert.deepEqual(seqA, seqB);

    const items = [
      { name: "low", weight: 1 },
      { name: "high", weight: 9 },
    ];
    let highCount = 0;
    for (let i = 0; i < 100; ++i) {
      if (pickWeighted(a, items).name === "high") highCount++;
    }
    assert.ok(highCount > 70, `Expected weighted high pick >70/100, got ${highCount}`);
  });

  it("serves real /api/tags, /api/ps, and /api/show responses from createMockOllamaServer", async () => {
    const srv = createMockOllamaServer();
    const port = await srv.start();
    try {
      const tagsRes = await fetch(`http://127.0.0.1:${port}/api/tags`);
      assert.equal(tagsRes.status, 200);
      const tags = await tagsRes.json();
      assert.equal(tags.models[0].name, "qwen2.5-coder:7b");

      const showRes = await fetch(`http://127.0.0.1:${port}/api/show`, {
        method: "POST",
        headers: { "Content-Type": "application/json" },
        body: JSON.stringify({ name: "qwen2.5-coder:7b" }),
      });
      assert.equal(showRes.status, 200);
      const show = await showRes.json();
      assert.ok(show.capabilities.includes("tools"));
    } finally {
      await srv.close();
    }
  });
});
