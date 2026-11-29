// =============================================================================
// apps/svpp-studio/scripts/e2e/cdp_client.mjs
// Zero-dependency Chrome DevTools Protocol (CDP) Real-Pointer Driver
// =============================================================================
// Uses Node.js built-in WebSocket + CDP Input.dispatchMouseEvent /
// Input.dispatchKeyEvent so every UI test exercises genuine hit-testing,
// stacking contexts, z-index occlusion, pointer capture, and HTML5 DnD —
// NEVER synthetic `element.click()` shortcuts.
// =============================================================================

export async function sleep(ms) {
  return new Promise((resolve) => setTimeout(resolve, ms));
}

export function assert(cond, msg) {
  if (!cond) {
    throw new Error(`Assertion failed: ${msg}`);
  }
}

const KEY_DEFS = {
  Escape: { code: "Escape", key: "Escape", keyCode: 27 },
  Enter: { code: "Enter", key: "Enter", keyCode: 13 },
  Tab: { code: "Tab", key: "Tab", keyCode: 9 },
  Backspace: { code: "Backspace", key: "Backspace", keyCode: 8 },
  Delete: { code: "Delete", key: "Delete", keyCode: 46 },
  Space: { code: "Space", key: " ", keyCode: 32, text: " " },
  " ": { code: "Space", key: " ", keyCode: 32, text: " " },
  ArrowUp: { code: "ArrowUp", key: "ArrowUp", keyCode: 38 },
  ArrowDown: { code: "ArrowDown", key: "ArrowDown", keyCode: 40 },
  ArrowLeft: { code: "ArrowLeft", key: "ArrowLeft", keyCode: 37 },
  ArrowRight: { code: "ArrowRight", key: "ArrowRight", keyCode: 39 },
  Home: { code: "Home", key: "Home", keyCode: 36 },
  End: { code: "End", key: "End", keyCode: 35 },
  "[": { code: "BracketLeft", key: "[", keyCode: 219, text: "[" },
  "]": { code: "BracketRight", key: "]", keyCode: 221, text: "]" },
  "+": { code: "Equal", key: "+", keyCode: 187, text: "+", shift: true },
  "=": { code: "Equal", key: "=", keyCode: 187, text: "=" },
  "-": { code: "Minus", key: "-", keyCode: 189, text: "-" },
  "?": { code: "Slash", key: "?", keyCode: 191, text: "?", shift: true },
  F5: { code: "F5", key: "F5", keyCode: 116 },
  F6: { code: "F6", key: "F6", keyCode: 117 },
  F7: { code: "F7", key: "F7", keyCode: 118 },
  F8: { code: "F8", key: "F8", keyCode: 119 },
};

export function resolveKeyDefinition(key) {
  if (KEY_DEFS[key]) return { ...KEY_DEFS[key] };
  if (typeof key === "string" && key.length === 1) {
    const upper = key.toUpperCase();
    const isLetter = upper >= "A" && upper <= "Z";
    const isDigit = key >= "0" && key <= "9";
    return {
      code: isLetter ? `Key${upper}` : isDigit ? `Digit${key}` : `Unidentified`,
      key,
      keyCode: upper.charCodeAt(0),
      text: key,
      shift: isLetter && key === upper,
    };
  }
  return { code: key, key, keyCode: 0 };
}

export function modifierBitmask({ alt = false, ctrl = false, meta = false, shift = false } = {}) {
  return (alt ? 1 : 0) | (ctrl ? 2 : 0) | (meta ? 4 : 0) | (shift ? 8 : 0);
}

/**
 * Pure helper: computes the 5 hit-test sample points (center + 4 inset corners)
 * for a bounding rectangle. Exported for unit testing.
 */
export function computeHitTestPoints(rect, inset = 4) {
  const w = Math.max(0, Number(rect.width) || 0);
  const h = Math.max(0, Number(rect.height) || 0);
  const dx = Math.min(inset, Math.max(1, w / 4));
  const dy = Math.min(inset, Math.max(1, h / 4));
  return [
    { name: "center", x: rect.left + w / 2, y: rect.top + h / 2 },
    { name: "top-left", x: rect.left + dx, y: rect.top + dy },
    { name: "top-right", x: rect.right - dx, y: rect.top + dy },
    { name: "bottom-left", x: rect.left + dx, y: rect.bottom - dy },
    { name: "bottom-right", x: rect.right - dx, y: rect.bottom - dy },
  ];
}

export class CdpClient {
  constructor(wsUrl, { defaultTimeoutMs = 15000 } = {}) {
    this.wsUrl = wsUrl;
    this.defaultTimeoutMs = defaultTimeoutMs;
    this.ws = null;
    this.nextId = 1;
    this.pending = new Map();
    this.listeners = new Map();
    this.viewport = { width: 1440, height: 900, deviceScaleFactor: 2 };
    this._viewportApplied = false;
    this._interceptedDragData = null;
    this._dragInterceptWaiter = null;
    this._dragInterceptEnabled = false;
  }

  async enableDragInterception() {
    if (this._dragInterceptEnabled) return;
    this.on("Input.dragIntercepted", (params) => {
      if (params?.data) {
        this._interceptedDragData = params.data;
        if (this._dragInterceptWaiter) {
          const resolve = this._dragInterceptWaiter;
          this._dragInterceptWaiter = null;
          resolve(params.data);
        }
      }
    });
    try {
      await this.send("Input.setInterceptDrags", { enabled: true });
      this._dragInterceptEnabled = true;
    } catch {
      // Older Chromium builds without setInterceptDrags fall back to mouse events
      this._dragInterceptEnabled = false;
    }
  }

  async connect() {
    this.ws = new WebSocket(this.wsUrl);
    await new Promise((resolve, reject) => {
      const timer = setTimeout(() => reject(new Error(`CDP connect timed out: ${this.wsUrl}`)), this.defaultTimeoutMs);
      this.ws.addEventListener(
        "open",
        () => {
          clearTimeout(timer);
          resolve();
        },
        { once: true },
      );
      this.ws.addEventListener(
        "error",
        (ev) => {
          clearTimeout(timer);
          reject(new Error(`CDP WS error: ${ev.message ?? ev}`));
        },
        { once: true },
      );
    });

    this.ws.addEventListener("message", (ev) => {
      const msg = JSON.parse(String(ev.data));
      if (msg.id !== undefined && this.pending.has(msg.id)) {
        const entry = this.pending.get(msg.id);
        this.pending.delete(msg.id);
        clearTimeout(entry.timer);
        if (msg.error) {
          entry.reject(new Error(`CDP error ${msg.error.code} (${entry.method}): ${msg.error.message}`));
        } else {
          entry.resolve(msg.result ?? {});
        }
      } else if (msg.method && this.listeners.has(msg.method)) {
        for (const fn of this.listeners.get(msg.method)) {
          try {
            fn(msg.params ?? {});
          } catch {
            // listener errors should not break message pump
          }
        }
      }
    });

    this.ws.addEventListener("close", () => {
      for (const [, entry] of this.pending) {
        clearTimeout(entry.timer);
        entry.reject(new Error(`CDP socket closed while waiting for ${entry.method}`));
      }
      this.pending.clear();
    });
  }

  on(method, fn) {
    if (!this.listeners.has(method)) this.listeners.set(method, []);
    this.listeners.get(method).push(fn);
  }

  send(method, params = {}, timeoutMs = this.defaultTimeoutMs) {
    const id = this.nextId++;
    return new Promise((resolve, reject) => {
      const timer = setTimeout(() => {
        if (this.pending.has(id)) {
          this.pending.delete(id);
          reject(new Error(`CDP command timed out after ${timeoutMs}ms: ${method}`));
        }
      }, timeoutMs);
      this.pending.set(id, { resolve, reject, timer, method });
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
      const desc =
        res.exceptionDetails.exception?.description ||
        res.exceptionDetails.text ||
        "JS exception";
      throw new Error(`Browser JS error: ${desc}`);
    }
    return res.result?.value;
  }

  async setViewport(width, height, deviceScaleFactor = 2) {
    if (
      this._viewportApplied &&
      this.viewport.width === width &&
      this.viewport.height === height &&
      this.viewport.deviceScaleFactor === deviceScaleFactor
    ) {
      return;
    }
    this.viewport = { width, height, deviceScaleFactor };
    await this.send("Emulation.setDeviceMetricsOverride", {
      width,
      height,
      deviceScaleFactor,
      mobile: false,
    });
    this._viewportApplied = true;
    await sleep(140);
  }

  async waitForSelector(selector, timeoutMs = 10000) {
    const deadline = Date.now() + timeoutMs;
    while (Date.now() < deadline) {
      const found = await this.evalJs(`return !!document.querySelector(${JSON.stringify(selector)});`);
      if (found) return selector;
      await sleep(75);
    }
    throw new Error(`Timed out waiting for selector: ${selector}`);
  }

  async waitForAnySelector(selectors, timeoutMs = 10000) {
    const deadline = Date.now() + timeoutMs;
    while (Date.now() < deadline) {
      const matched = await this.evalJs(`
        const sels = ${JSON.stringify(selectors)};
        for (const s of sels) {
          const el = document.querySelector(s);
          if (el) {
            const r = el.getBoundingClientRect();
            const cs = getComputedStyle(el);
            if (r.width > 0 && r.height > 0 && cs.visibility !== "hidden" && cs.display !== "none") {
              return s;
            }
          }
        }
        return null;
      `);
      if (matched) return matched;
      await sleep(75);
    }
    throw new Error(`Timed out waiting for any selector: ${selectors.join(" | ")}`);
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

  async getBox(selector, { scrollIntoView = true } = {}) {
    const box = await this.evalJs(`
      const el = document.querySelector(${JSON.stringify(selector)});
      if (!el) return null;
      if (${JSON.stringify(scrollIntoView)}) {
        el.scrollIntoView({ block: "nearest", inline: "nearest" });
      }
      const r = el.getBoundingClientRect();
      return {
        left: r.left,
        top: r.top,
        right: r.right,
        bottom: r.bottom,
        width: r.width,
        height: r.height,
        cx: r.left + r.width / 2,
        cy: r.top + r.height / 2,
        disabled: Boolean(el.disabled),
        tag: el.tagName.toLowerCase(),
        text: (el.textContent || "").trim().slice(0, 80),
      };
    `);
    if (!box) throw new Error(`Element not found for getBox: ${selector}`);
    if (box.width <= 0 || box.height <= 0) {
      throw new Error(`Element has zero size (${box.width}x${box.height}): ${selector}`);
    }
    return box;
  }

  async resolveTargetPoint(target, { offsetX = 0, offsetY = 0, requireEnabled = false } = {}) {
    if (typeof target === "object" && target !== null && typeof target.x === "number" && typeof target.y === "number") {
      return { x: target.x + offsetX, y: target.y + offsetY, box: null };
    }
    const selector = String(target);
    await this.waitForSelector(selector);
    const box = await this.getBox(selector);
    if (requireEnabled && box.disabled) {
      throw new Error(`Target control is disabled: ${selector}`);
    }
    return { x: box.cx + offsetX, y: box.cy + offsetY, box };
  }

  // ---------------------------------------------------------------------------
  // Real Pointer & Keyboard Primitives (CDP Input.dispatchMouseEvent / KeyEvent)
  // ---------------------------------------------------------------------------

  async realMove(x, y, { buttons = 0, modifiers = 0 } = {}) {
    await this.send("Input.dispatchMouseEvent", {
      type: "mouseMoved",
      x: Math.round(x * 10) / 10,
      y: Math.round(y * 10) / 10,
      buttons,
      modifiers,
      pointerType: "mouse",
    });
  }

  async realClick(target, opts = {}) {
    const {
      button = "left",
      clickCount = 1,
      shift = false,
      ctrl = false,
      alt = false,
      meta = false,
      offsetX = 0,
      offsetY = 0,
      verifyUnoccluded = false,
      settleMs = 60,
    } = opts;
    if (verifyUnoccluded && typeof target === "string") {
      await this.assertUnoccluded(target);
    }
    const { x, y } = await this.resolveTargetPoint(target, {
      offsetX,
      offsetY,
      requireEnabled: button === "left",
    });
    const modifiers = modifierBitmask({ alt, ctrl, meta, shift });
    const buttons = button === "right" ? 2 : button === "middle" ? 4 : 1;

    await this.realMove(x, y, { modifiers });
    for (let i = 1; i <= clickCount; ++i) {
      await this.send("Input.dispatchMouseEvent", {
        type: "mousePressed",
        x,
        y,
        button,
        buttons,
        clickCount: i,
        modifiers,
        pointerType: "mouse",
      });
      await sleep(20);
      await this.send("Input.dispatchMouseEvent", {
        type: "mouseReleased",
        x,
        y,
        button,
        buttons: 0,
        clickCount: i,
        modifiers,
        pointerType: "mouse",
      });
      if (i < clickCount) await sleep(25);
    }
    if (settleMs > 0) await sleep(settleMs);
    return { x, y };
  }

  async realDoubleClick(target, opts = {}) {
    return this.realClick(target, { ...opts, clickCount: 2 });
  }

  async realRightClick(target, opts = {}) {
    const { offsetX = 0, offsetY = 0, settleMs = 90 } = opts;
    const { x, y } = await this.resolveTargetPoint(target, { offsetX, offsetY });
    await this.realMove(x, y);
    await this.send("Input.dispatchMouseEvent", {
      type: "mousePressed",
      x,
      y,
      button: "right",
      buttons: 2,
      clickCount: 1,
      pointerType: "mouse",
    });
    await sleep(25);
    await this.send("Input.dispatchMouseEvent", {
      type: "mouseReleased",
      x,
      y,
      button: "right",
      buttons: 0,
      clickCount: 1,
      pointerType: "mouse",
    });
    if (settleMs > 0) await sleep(settleMs);
    return { x, y };
  }

  async realDrag(fromTarget, toTarget, opts = {}) {
    const {
      steps = 12,
      stepDelayMs = 18,
      button = "left",
      shift = false,
      ctrl = false,
      alt = false,
      meta = false,
      onMidDrag = null,
      cancelWithEscape = false,
      settleMs = 120,
    } = opts;
    const start = await this.resolveTargetPoint(fromTarget);
    const end = await this.resolveTargetPoint(toTarget);
    const modifiers = modifierBitmask({ alt, ctrl, meta, shift });
    const buttons = button === "middle" ? 4 : button === "right" ? 2 : 1;

    this._interceptedDragData = null;
    let dragEntered = false;

    await this.realMove(start.x, start.y, { modifiers });
    await sleep(20);
    await this.send("Input.dispatchMouseEvent", {
      type: "mousePressed",
      x: start.x,
      y: start.y,
      button,
      buttons,
      clickCount: 1,
      modifiers,
      pointerType: "mouse",
    });
    await sleep(25);

    let midResult = null;
    const midStep = Math.max(1, Math.floor(steps / 2));
    for (let s = 1; s <= steps; ++s) {
      const t = s / steps;
      const cx = Math.round((start.x + (end.x - start.x) * t) * 10) / 10;
      const cy = Math.round((start.y + (end.y - start.y) * t) * 10) / 10;

      if (this._interceptedDragData) {
        if (!dragEntered) {
          await this.send("Input.dispatchDragEvent", {
            type: "dragEnter",
            x: cx,
            y: cy,
            data: this._interceptedDragData,
            modifiers,
          });
          dragEntered = true;
        }
        await this.send("Input.dispatchDragEvent", {
          type: "dragOver",
          x: cx,
          y: cy,
          data: this._interceptedDragData,
          modifiers,
        });
      } else {
        // Race mouseMoved against Input.dragIntercepted so HTML5 draggable
        // elements hand off immediately to Input.dispatchDragEvent without waiting.
        const dragPromise = new Promise((resolve) => {
          this._dragInterceptWaiter = resolve;
        });
        const movePromise = this.realMove(cx, cy, { buttons, modifiers }).catch(() => {});
        await Promise.race([movePromise, dragPromise]);
        this._dragInterceptWaiter = null;
        if (this._interceptedDragData && !dragEntered) {
          await this.send("Input.dispatchDragEvent", {
            type: "dragEnter",
            x: cx,
            y: cy,
            data: this._interceptedDragData,
            modifiers,
          });
          dragEntered = true;
        }
      }
      await sleep(stepDelayMs);
      if (s === midStep && typeof onMidDrag === "function") {
        midResult = await onMidDrag({ x: cx, y: cy, step: s, html5Drag: Boolean(this._interceptedDragData) });
      }
    }

    if (cancelWithEscape) {
      await this.realKey("Escape");
      await sleep(40);
    }

    if (this._interceptedDragData) {
      if (!cancelWithEscape) {
        await this.send("Input.dispatchDragEvent", {
          type: "drop",
          x: Math.round(end.x * 10) / 10,
          y: Math.round(end.y * 10) / 10,
          data: this._interceptedDragData,
          modifiers,
        });
      } else {
        await this.send("Input.dispatchDragEvent", {
          type: "dragLeave",
          x: Math.round(end.x * 10) / 10,
          y: Math.round(end.y * 10) / 10,
          data: this._interceptedDragData,
          modifiers,
        }).catch(() => {});
      }
      await this.send("Input.dispatchMouseEvent", {
        type: "mouseReleased",
        x: Math.round(end.x * 10) / 10,
        y: Math.round(end.y * 10) / 10,
        button,
        buttons: 0,
        clickCount: 1,
        modifiers,
        pointerType: "mouse",
      }).catch(() => {});
      this._interceptedDragData = null;
    } else {
      await this.send("Input.dispatchMouseEvent", {
        type: "mouseReleased",
        x: Math.round(end.x * 10) / 10,
        y: Math.round(end.y * 10) / 10,
        button,
        buttons: 0,
        clickCount: 1,
        modifiers,
        pointerType: "mouse",
      });
    }
    if (settleMs > 0) await sleep(settleMs);
    return { start, end, midResult, html5Drag: dragEntered };
  }

  async realWheel(target, { deltaX = 0, deltaY = -120, ctrl = false, shift = false, settleMs = 100 } = {}) {
    const { x, y } = await this.resolveTargetPoint(target);
    const modifiers = modifierBitmask({ ctrl, shift });
    await this.realMove(x, y, { modifiers });
    await this.send("Input.dispatchMouseEvent", {
      type: "mouseWheel",
      x,
      y,
      deltaX,
      deltaY,
      modifiers,
      pointerType: "mouse",
    });
    if (settleMs > 0) await sleep(settleMs);
  }

  async realKey(key, opts = {}) {
    const def = resolveKeyDefinition(key);
    const modifiers = modifierBitmask({
      alt: !!opts.alt,
      ctrl: !!opts.ctrl,
      meta: !!opts.meta,
      shift: opts.shift !== undefined ? !!opts.shift : !!def.shift,
    });
    const base = {
      key: def.key,
      code: def.code,
      windowsVirtualKeyCode: def.keyCode,
      nativeVirtualKeyCode: def.keyCode,
      modifiers,
    };
    await this.send("Input.dispatchKeyEvent", {
      ...base,
      type: def.text ? "keyDown" : "rawKeyDown",
      ...(def.text ? { text: def.text, unmodifiedText: def.text } : {}),
    });
    await sleep(18);
    await this.send("Input.dispatchKeyEvent", {
      ...base,
      type: "keyUp",
    });
    if (opts.settleMs ?? 50) await sleep(opts.settleMs ?? 50);
  }

  async realType(text, { clearFirst = false, selector = null } = {}) {
    if (selector) {
      await this.realClick(selector);
      if (clearFirst) {
        await this.evalJs(`
          const el = document.querySelector(${JSON.stringify(selector)});
          if (el && "select" in el) el.select();
        `);
        await this.realKey("Backspace");
      }
    }
    await this.send("Input.insertText", { text: String(text) });
    await sleep(40);
  }

  async selectOption(selector, value) {
    await this.waitForSelector(selector);
    const ok = await this.evalJs(`
      const el = document.querySelector(${JSON.stringify(selector)});
      if (!el || el.tagName !== "SELECT") return { ok: false, reason: "not a select" };
      const hasOpt = Array.from(el.options).some((o) => o.value === ${JSON.stringify(String(value))});
      if (!hasOpt) {
        return {
          ok: false,
          reason: "option not found: " + ${JSON.stringify(String(value))},
          options: Array.from(el.options).map((o) => o.value),
        };
      }
      const setter = Object.getOwnPropertyDescriptor(HTMLSelectElement.prototype, "value").set;
      setter.call(el, ${JSON.stringify(String(value))});
      el.dispatchEvent(new Event("input", { bubbles: true }));
      el.dispatchEvent(new Event("change", { bubbles: true }));
      return { ok: true, value: el.value };
    `);
    if (!ok?.ok) {
      throw new Error(`selectOption(${selector}, ${value}) failed: ${JSON.stringify(ok)}`);
    }
    await sleep(100);
  }

  // ---------------------------------------------------------------------------
  // Layer 2 Hit-Test & Occlusion Invariant (`elementFromPoint` 5-point probe)
  // ---------------------------------------------------------------------------

  async probeOcclusion(selector, { inset = 4, requireInViewport = true } = {}) {
    return this.evalJs(`
      const el = document.querySelector(${JSON.stringify(selector)});
      if (!el) return { found: false, selector: ${JSON.stringify(selector)} };
      const cs = getComputedStyle(el);
      const r = el.getBoundingClientRect();
      const vw = window.innerWidth;
      const vh = window.innerHeight;
      const w = r.width;
      const h = r.height;
      const dx = Math.min(${Number(inset)}, Math.max(1, w / 4));
      const dy = Math.min(${Number(inset)}, Math.max(1, h / 4));
      const points = [
        { name: "center", x: r.left + w / 2, y: r.top + h / 2 },
        { name: "top-left", x: r.left + dx, y: r.top + dy },
        { name: "top-right", x: r.right - dx, y: r.top + dy },
        { name: "bottom-left", x: r.left + dx, y: r.bottom - dy },
        { name: "bottom-right", x: r.right - dx, y: r.bottom - dy },
      ];
      const describe = (node) => {
        if (!node) return null;
        const ncs = getComputedStyle(node);
        const nr = node.getBoundingClientRect();
        return {
          tag: node.tagName.toLowerCase(),
          id: node.id || null,
          testid: node.getAttribute("data-testid") || null,
          className: typeof node.className === "string" ? node.className.slice(0, 120) : "",
          role: node.getAttribute("role") || null,
          zIndex: ncs.zIndex,
          text: (node.textContent || "").trim().slice(0, 60),
          rect: { left: Math.round(nr.left), top: Math.round(nr.top), right: Math.round(nr.right), bottom: Math.round(nr.bottom) },
        };
      };
      const failures = [];
      if (cs.display === "none" || cs.visibility === "hidden" || parseFloat(cs.opacity || "1") <= 0.05) {
        failures.push({ point: "visibility", reason: "element is hidden", display: cs.display, visibility: cs.visibility, opacity: cs.opacity });
      }
      if (w < 4 || h < 4) {
        failures.push({ point: "size", reason: "element box too small", width: w, height: h });
      }
      if (${JSON.stringify(requireInViewport)}) {
        if (r.left < -1 || r.top < -1 || r.right > vw + 1 || r.bottom > vh + 1) {
          failures.push({
            point: "viewport",
            reason: "element clips outside viewport",
            rect: { left: Math.round(r.left), top: Math.round(r.top), right: Math.round(r.right), bottom: Math.round(r.bottom) },
            viewport: { width: vw, height: vh },
          });
        }
      }
      for (const pt of points) {
        const hit = document.elementFromPoint(pt.x, pt.y);
        const owned = hit && (hit === el || el.contains(hit));
        if (!owned) {
          failures.push({
            point: pt.name,
            x: Math.round(pt.x),
            y: Math.round(pt.y),
            reason: hit ? "occluded by another element" : "elementFromPoint returned null (offscreen/pointer-events:none)",
            occluder: describe(hit),
          });
        }
      }
      return {
        found: true,
        ok: failures.length === 0,
        selector: ${JSON.stringify(selector)},
        target: describe(el),
        failures,
      };
    `);
  }

  async assertUnoccluded(selector, opts = {}) {
    const res = await this.probeOcclusion(selector, opts);
    if (!res.found) {
      throw new Error(`Occlusion check failed: selector not found: ${selector}`);
    }
    if (!res.ok) {
      const details = res.failures
        .map((f) => {
          const occ = f.occluder
            ? `occluder=<${f.occluder.tag} class="${f.occluder.className}" testid="${f.occluder.testid}" z=${f.occluder.zIndex} rect=${JSON.stringify(f.occluder.rect)}>`
            : JSON.stringify(f);
          return `[${f.point} @ (${f.x ?? "?"},${f.y ?? "?"}): ${f.reason}; ${occ}]`;
        })
        .join("; ");
      throw new Error(`OCCLUSION DETECTED on ${selector}: ${details}`);
    }
    return res;
  }

  /**
   * Verifies a menu/popover container AND its top, middle, and bottom visible
   * items are all unoccluded via elementFromPoint. Catches partial z-index
   * layering bugs (e.g., MenuBar dropdown dipping behind Dockview dark header).
   */
  async assertUnoccludedMenuItems(menuSelector) {
    await this.assertUnoccluded(menuSelector, { inset: 4, requireInViewport: true });
    const itemProbe = await this.evalJs(`
      const menu = document.querySelector(${JSON.stringify(menuSelector)});
      if (!menu) return { ok: false, reason: "menu missing" };
      const items = Array.from(menu.querySelectorAll('[role="menuitem"], button, .menu-item, .portal-menu-item'))
        .filter((el) => {
          const r = el.getBoundingClientRect();
          const cs = getComputedStyle(el);
          return r.width > 4 && r.height > 4 && cs.display !== "none" && cs.visibility !== "hidden";
        });
      if (items.length === 0) return { ok: false, reason: "no visible menu items inside " + ${JSON.stringify(menuSelector)} };
      const indices = Array.from(new Set([0, Math.floor(items.length / 2), items.length - 1]));
      const failures = [];
      for (const idx of indices) {
        const it = items[idx];
        const r = it.getBoundingClientRect();
        const cx = r.left + r.width / 2;
        const cy = r.top + r.height / 2;
        const hit = document.elementFromPoint(cx, cy);
        if (!hit || (hit !== it && !it.contains(hit) && !menu.contains(hit))) {
          failures.push({
            index: idx,
            label: (it.textContent || "").trim().slice(0, 50),
            x: Math.round(cx),
            y: Math.round(cy),
            occluder: hit ? { tag: hit.tagName.toLowerCase(), className: String(hit.className || "").slice(0, 100), testid: hit.getAttribute("data-testid") } : null,
          });
        }
      }
      return { ok: failures.length === 0, checked: indices.length, totalItems: items.length, failures };
    `);
    if (!itemProbe.ok) {
      throw new Error(
        `Menu item occlusion failure in ${menuSelector}: ${JSON.stringify(itemProbe.failures || itemProbe.reason)}`,
      );
    }
    return itemProbe;
  }

  async captureScreenshotPng() {
    const shot = await this.send("Page.captureScreenshot", { format: "png" });
    return Buffer.from(shot.data, "base64");
  }

  async close() {
    if (this.ws) {
      try {
        this.ws.close();
      } catch {
        // ignore
      }
      this.ws = null;
    }
  }
}
