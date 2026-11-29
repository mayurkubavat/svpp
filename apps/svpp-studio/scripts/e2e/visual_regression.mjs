// =============================================================================
// apps/svpp-studio/scripts/e2e/visual_regression.mjs
// Layer 4 Visual Regression & Zero-Dependency Pure-Node PNG Pixel Comparator
// =============================================================================
// Captures deterministic full-window screenshots across Light, Dark, and Hi-Con
// canonical states and performs lossless pure-Node PNG decoding & pixel-diff
// comparison (with optional diff-image generation) — ZERO npm dependencies.
// =============================================================================

import { createHash } from "node:crypto";
import { existsSync, mkdirSync, readFileSync, writeFileSync } from "node:fs";
import path from "node:path";
import { deflateSync, inflateSync } from "node:zlib";
import { sleep } from "./cdp_client.mjs";
import { resizeDockviewPaneToWidth } from "./layout_audit.mjs";

const PNG_SIG = Buffer.from([137, 80, 78, 71, 13, 10, 26, 10]);

// Standard PNG CRC32 table
const CRC_TABLE = (() => {
  const tbl = new Uint32Array(256);
  for (let n = 0; n < 256; ++n) {
    let c = n;
    for (let k = 0; k < 8; ++k) {
      c = c & 1 ? 0xedb88320 ^ (c >>> 1) : c >>> 1;
    }
    tbl[n] = c >>> 0;
  }
  return tbl;
})();

function crc32(buf) {
  let c = 0xffffffff;
  for (let i = 0; i < buf.length; ++i) {
    c = CRC_TABLE[(c ^ buf[i]) & 0xff] ^ (c >>> 8);
  }
  return (c ^ 0xffffffff) >>> 0;
}

function paethPredictor(a, b, c) {
  const p = a + b - c;
  const pa = Math.abs(p - a);
  const pb = Math.abs(p - b);
  const pc = Math.abs(p - c);
  if (pa <= pb && pa <= pc) return a;
  if (pb <= pc) return b;
  return c;
}

/**
 * Pure-Node PNG decoder supporting 8-bit RGB (colorType 2) & RGBA (colorType 6)
 * with all 5 PNG scanline filters (None, Sub, Up, Average, Paeth).
 * Returns `{ width, height, rgba: Uint8Array }`.
 */
export function decodePng(buffer) {
  const buf = Buffer.isBuffer(buffer) ? buffer : Buffer.from(buffer);
  if (buf.length < 24 || !buf.subarray(0, 8).equals(PNG_SIG)) {
    throw new Error("Invalid PNG signature");
  }

  let offset = 8;
  let width = 0;
  let height = 0;
  let bitDepth = 0;
  let colorType = 0;
  const idatChunks = [];

  while (offset + 12 <= buf.length) {
    const len = buf.readUInt32BE(offset);
    const type = buf.toString("ascii", offset + 4, offset + 8);
    const dataStart = offset + 8;
    const dataEnd = dataStart + len;
    if (dataEnd + 4 > buf.length) {
      throw new Error(`Truncated PNG chunk: ${type}`);
    }
    const data = buf.subarray(dataStart, dataEnd);
    if (type === "IHDR") {
      width = data.readUInt32BE(0);
      height = data.readUInt32BE(4);
      bitDepth = data[8];
      colorType = data[9];
      const interlace = data[12];
      if (bitDepth !== 8) throw new Error(`Unsupported PNG bitDepth=${bitDepth}`);
      if (colorType !== 2 && colorType !== 6) {
        throw new Error(`Unsupported PNG colorType=${colorType} (expected 2=RGB or 6=RGBA)`);
      }
      if (interlace !== 0) throw new Error("Interlaced PNGs are not supported");
    } else if (type === "IDAT") {
      idatChunks.push(data);
    } else if (type === "IEND") {
      break;
    }
    offset = dataEnd + 4;
  }

  if (width <= 0 || height <= 0 || idatChunks.length === 0) {
    throw new Error("PNG missing IHDR or IDAT");
  }

  const bpp = colorType === 6 ? 4 : 3;
  const stride = width * bpp;
  const raw = inflateSync(Buffer.concat(idatChunks));
  const expected = height * (stride + 1);
  if (raw.length < expected) {
    throw new Error(`Inflated PNG too short: ${raw.length} < ${expected}`);
  }

  const recon = new Uint8Array(height * stride);
  for (let y = 0; y < height; ++y) {
    const filter = raw[y * (stride + 1)];
    const rowIn = y * (stride + 1) + 1;
    const rowOut = y * stride;
    const prevOut = (y - 1) * stride;

    for (let x = 0; x < stride; ++x) {
      const f = raw[rowIn + x];
      const a = x >= bpp ? recon[rowOut + x - bpp] : 0;
      const b = y > 0 ? recon[prevOut + x] : 0;
      const c = x >= bpp && y > 0 ? recon[prevOut + x - bpp] : 0;

      let v;
      if (filter === 0) v = f;
      else if (filter === 1) v = (f + a) & 0xff;
      else if (filter === 2) v = (f + b) & 0xff;
      else if (filter === 3) v = (f + ((a + b) >>> 1)) & 0xff;
      else if (filter === 4) v = (f + paethPredictor(a, b, c)) & 0xff;
      else throw new Error(`Unknown PNG scanline filter ${filter} at row ${y}`);

      recon[rowOut + x] = v;
    }
  }

  if (bpp === 4) {
    return { width, height, rgba: recon };
  }

  // Expand RGB -> RGBA
  const rgba = new Uint8Array(width * height * 4);
  for (let i = 0, j = 0; i < recon.length; i += 3, j += 4) {
    rgba[j] = recon[i];
    rgba[j + 1] = recon[i + 1];
    rgba[j + 2] = recon[i + 2];
    rgba[j + 3] = 255;
  }
  return { width, height, rgba };
}

function makeChunk(type, data) {
  const typeBuf = Buffer.from(type, "ascii");
  const lenBuf = Buffer.alloc(4);
  lenBuf.writeUInt32BE(data.length, 0);
  const crcInput = Buffer.concat([typeBuf, data]);
  const crcBuf = Buffer.alloc(4);
  crcBuf.writeUInt32BE(crc32(crcInput), 0);
  return Buffer.concat([lenBuf, crcInput, crcBuf]);
}

/**
 * Pure-Node RGBA PNG encoder (filter=0 None, deflateSync).
 */
export function encodePngRgba(width, height, rgba) {
  const stride = width * 4;
  if (rgba.length !== width * height * 4) {
    throw new Error(`RGBA buffer length mismatch: ${rgba.length} != ${width * height * 4}`);
  }
  const ihdr = Buffer.alloc(13);
  ihdr.writeUInt32BE(width, 0);
  ihdr.writeUInt32BE(height, 4);
  ihdr[8] = 8; // bit depth
  ihdr[9] = 6; // RGBA
  ihdr[10] = 0;
  ihdr[11] = 0;
  ihdr[12] = 0;

  const raw = Buffer.alloc(height * (stride + 1));
  for (let y = 0; y < height; ++y) {
    raw[y * (stride + 1)] = 0;
    raw.set(rgba.subarray(y * stride, (y + 1) * stride), y * (stride + 1) + 1);
  }
  const compressed = deflateSync(raw, { level: 6 });

  return Buffer.concat([
    PNG_SIG,
    makeChunk("IHDR", ihdr),
    makeChunk("IDAT", compressed),
    makeChunk("IEND", Buffer.alloc(0)),
  ]);
}

/**
 * Compares two PNG buffers pixel-by-pixel.
 * Returns `{ pass, width, height, totalPixels, diffPixels, diffRatio, maxChannelDelta, reason?, diffPng? }`.
 */
export function comparePngBuffers(actualBuf, goldenBuf, opts = {}) {
  const { channelTolerance = 2, maxDiffRatio = 0.005, generateDiffPng = false } = opts;

  const actual = decodePng(actualBuf);
  const golden = decodePng(goldenBuf);
  if (actual.width !== golden.width || actual.height !== golden.height) {
    return {
      pass: false,
      width: actual.width,
      height: actual.height,
      goldenWidth: golden.width,
      goldenHeight: golden.height,
      totalPixels: actual.width * actual.height,
      diffPixels: actual.width * actual.height,
      diffRatio: 1,
      maxChannelDelta: 255,
      reason: `Dimension mismatch: actual ${actual.width}x${actual.height} vs golden ${golden.width}x${golden.height}`,
    };
  }

  const totalPixels = actual.width * actual.height;
  let diffPixels = 0;
  let maxChannelDelta = 0;
  const diffRgba = generateDiffPng ? new Uint8Array(totalPixels * 4) : null;

  for (let p = 0; p < totalPixels; ++p) {
    const off = p * 4;
    const dr = Math.abs(actual.rgba[off] - golden.rgba[off]);
    const dg = Math.abs(actual.rgba[off + 1] - golden.rgba[off + 1]);
    const db = Math.abs(actual.rgba[off + 2] - golden.rgba[off + 2]);
    const da = Math.abs(actual.rgba[off + 3] - golden.rgba[off + 3]);
    const d = Math.max(dr, dg, db, da);
    if (d > maxChannelDelta) maxChannelDelta = d;

    if (d > channelTolerance) {
      diffPixels++;
      if (diffRgba) {
        diffRgba[off] = 255;
        diffRgba[off + 1] = 24;
        diffRgba[off + 2] = 96;
        diffRgba[off + 3] = 255;
      }
    } else if (diffRgba) {
      // Dimmed grayscale copy of matching pixels for easy visual inspection
      const luma = Math.round(
        (actual.rgba[off] * 0.299 + actual.rgba[off + 1] * 0.587 + actual.rgba[off + 2] * 0.114) * 0.45,
      );
      diffRgba[off] = luma;
      diffRgba[off + 1] = luma;
      diffRgba[off + 2] = luma;
      diffRgba[off + 3] = 255;
    }
  }

  const diffRatio = totalPixels > 0 ? diffPixels / totalPixels : 0;
  const pass = diffRatio <= maxDiffRatio;
  return {
    pass,
    width: actual.width,
    height: actual.height,
    totalPixels,
    diffPixels,
    diffRatio: Math.round(diffRatio * 1000000) / 1000000,
    maxChannelDelta,
    ...(diffRgba && !pass ? { diffPng: encodePngRgba(actual.width, actual.height, diffRgba) } : {}),
  };
}

/**
 * Counts distinct RGB colors (quantized to 4 bits/channel) in a PNG buffer.
 * Used by Layer 3 canvas non-blank verification to prove real waveform rendering.
 */
export function analyzePngColorDiversity(pngBuf) {
  const { width, height, rgba } = decodePng(pngBuf);
  const buckets = new Set();
  const stride = Math.max(1, Math.floor((width * height) / 40000));
  for (let p = 0; p < width * height; p += stride) {
    const off = p * 4;
    const key = ((rgba[off] >> 4) << 8) | ((rgba[off + 1] >> 4) << 4) | (rgba[off + 2] >> 4);
    buckets.add(key);
  }
  return { width, height, distinctColorBuckets: buckets.size };
}

function sha256Hex(buf) {
  return createHash("sha256").update(buf).digest("hex").slice(0, 16);
}

/**
 * Captures canonical Layer 4 full-window screenshots across Light, Dark, and
 * Hi-Con themes plus key regression states (menu-open, narrow-copilot,
 * zoomed-waveform-with-markers) and optionally compares/updates golden PNGs.
 */
export async function captureCanonicalStates(cdp, outDir, opts = {}) {
  const {
    goldensDir = null,
    checkGoldens = false,
    updateGoldens = false,
    channelTolerance = 3,
    maxDiffRatio = 0.008,
  } = opts;

  mkdirSync(outDir, { recursive: true });
  if (updateGoldens && goldensDir) {
    mkdirSync(goldensDir, { recursive: true });
  }

  const records = [];
  const goldenFailures = [];

  const snap = async (id, caption) => {
    await sleep(180);
    const png = await cdp.captureScreenshotPng();
    const filePath = path.join(outDir, `${id}.png`);
    writeFileSync(filePath, png);
    const decoded = decodePng(png);
    const entry = {
      id,
      caption,
      filePath,
      width: decoded.width,
      height: decoded.height,
      bytes: png.length,
      sha256: sha256Hex(png),
    };

    if (goldensDir) {
      const goldenPath = path.join(goldensDir, `${id}.png`);
      if (updateGoldens) {
        writeFileSync(goldenPath, png);
        entry.golden = { updated: true, path: goldenPath };
      } else if (checkGoldens) {
        if (!existsSync(goldenPath)) {
          entry.golden = { pass: false, reason: `Missing golden: ${goldenPath}` };
          goldenFailures.push(`${id}: missing golden ${goldenPath}`);
        } else {
          const goldenBuf = readFileSync(goldenPath);
          const cmp = comparePngBuffers(png, goldenBuf, {
            channelTolerance,
            maxDiffRatio,
            generateDiffPng: true,
          });
          entry.golden = {
            pass: cmp.pass,
            diffPixels: cmp.diffPixels,
            diffRatio: cmp.diffRatio,
            maxChannelDelta: cmp.maxChannelDelta,
            ...(cmp.reason ? { reason: cmp.reason } : {}),
          };
          if (!cmp.pass) {
            if (cmp.diffPng) {
              const diffPath = path.join(outDir, `${id}.diff.png`);
              writeFileSync(diffPath, cmp.diffPng);
              entry.golden.diffPath = diffPath;
            }
            goldenFailures.push(
              `${id}: pixel diff ${(cmp.diffRatio * 100).toFixed(3)}% (${cmp.diffPixels}px, maxΔ=${cmp.maxChannelDelta})`,
            );
          }
        }
      }
    }

    records.push(entry);
    return entry;
  };

  try {
    await cdp.setViewport(1440, 900, 2);
    // Ensure canonical svSource tab is active when visual runs after other suites
    await cdp.evalJs(`
      const rtlTab = Array.from(document.querySelectorAll(".dv-tab")).find((t) => /svSource|RTL Source/i.test(t.textContent || ""));
      if (rtlTab) rtlTab.click();
    `);
    await sleep(80);

    // 1. Light default (Graphite Mono Light — svAgent OFF by default)
    await cdp.selectOption('[data-testid="theme-switcher"]', "graphite-mono-light");
    await sleep(120);
    await snap("light_default", "SV++ — Graphite Mono Light (1440x900)");

    // 2. Light narrow svAgent (~240px): open explicitly for audit, then close again
    let openedSvAgent = false;
    let copilotSel = await cdp.evalJs(`
      for (const s of ['[data-testid="proposals-copilot"]', '.copilot-pane']) {
        if (document.querySelector(s)) return s;
      }
      return null;
    `);
    if (!copilotSel) {
      await cdp.realClick('[data-testid="tb-toggle-right"]');
      await cdp.waitForSelector('[data-testid="proposals-copilot"]', 4000);
      openedSvAgent = true;
      copilotSel = '[data-testid="proposals-copilot"]';
    }
    let copilotOrigWidth = 0;
    if (copilotSel) {
      copilotOrigWidth = await cdp.evalJs(
        `return Math.round(document.querySelector(${JSON.stringify(copilotSel)})?.getBoundingClientRect().width ?? 0);`,
      );
      await resizeDockviewPaneToWidth(cdp, copilotSel, 240);
      await snap("light_narrow_copilot", "SV++ — Narrow svAgent 240px zero-overlap layout");
      if (copilotOrigWidth > 0) {
        await resizeDockviewPaneToWidth(cdp, copilotSel, copilotOrigWidth);
      }
    }
    if (openedSvAgent) {
      await cdp.realClick('[data-testid="tb-toggle-right"]');
      await cdp.waitForCondition(
        "svAgent closed after narrow visual shot",
        `return !document.querySelector('[data-testid="proposals-copilot"]');`,
        4000,
      );
    }

    // 3. Dark default (Graphite Mono Dark)
    await cdp.selectOption('[data-testid="theme-switcher"]', "graphite-mono-dark");
    await sleep(120);
    await snap("dark_default", "SV++ — Graphite Mono Dark (1440x900)");

    // 4. Dark with View MenuBar Portal dropdown open over dark Dockview headers
    const viewTrigger = await cdp.evalJs(`
      if (document.querySelector('[data-testid="menu-trigger-View"]')) return '[data-testid="menu-trigger-View"]';
      const btn = Array.from(document.querySelectorAll('header .menu-title')).find((b) => b.textContent?.trim() === "View");
      if (btn) { btn.setAttribute("data-e2e-view-trigger", "1"); return '[data-e2e-view-trigger="1"]'; }
      return null;
    `);
    if (viewTrigger) {
      await cdp.realClick(viewTrigger);
      await sleep(120);
      await snap("dark_menu_open", "SV++ — Dark theme MenuBar Portal dropdown above Dockview");
      await cdp.realKey("Escape");
      await sleep(80);
    }

    // 5. Dark zoomed svWave with named marker & cursors
    const hasWave = await cdp.evalJs(`return !!document.querySelector('[data-testid="wave-canvas"], [data-testid="trace-view"] canvas');`);
    if (hasWave) {
      const canvasSel = await cdp.evalJs(
        `return document.querySelector('[data-testid="wave-canvas"]') ? '[data-testid="wave-canvas"]' : '[data-testid="trace-view"] canvas';`,
      );
      const box = await cdp.getBox(canvasSel);
      // Place C1, Shift+Click C2, zoom left-to-right, and drop a marker
      await cdp.realClick({ x: box.left + box.width * 0.35, y: box.top + Math.min(60, box.height * 0.5) });
      await cdp.realClick(
        { x: box.left + box.width * 0.65, y: box.top + Math.min(60, box.height * 0.5) },
        { shift: true },
      );
      const addMarkerExists = await cdp.evalJs(`return !!document.querySelector('[data-testid="wave-add-marker"]');`);
      if (addMarkerExists) {
        await cdp.realClick('[data-testid="wave-add-marker"]');
      } else {
        await cdp.realKey("m");
      }
      await sleep(140);
      await snap("dark_zoomed_wave_markers", "SV++ — svWave with Cursors & Markers");
    }

    // 6. Hi-Con default
    await cdp.selectOption('[data-testid="theme-switcher"]', "high-contrast");
    await sleep(120);
    await snap("hicon_default", "SV++ — High Contrast Light (1440x900)");
  } finally {
    try {
      await cdp.selectOption('[data-testid="theme-switcher"]', "graphite-mono-light");
      await cdp.setViewport(1440, 900, 2);
    } catch {
      // ignore teardown errors
    }
  }

  const manifest = {
    generatedAt: new Date().toISOString(),
    captures: records,
    goldenCheckEnabled: checkGoldens,
    goldenUpdateEnabled: updateGoldens,
    goldenFailures,
    ok: goldenFailures.length === 0,
  };
  writeFileSync(path.join(outDir, "visual_manifest.json"), JSON.stringify(manifest, null, 2));

  if (checkGoldens && goldenFailures.length > 0) {
    throw new Error(`Layer 4 Visual Regression golden mismatches:\n  - ${goldenFailures.join("\n  - ")}`);
  }

  return manifest;
}
