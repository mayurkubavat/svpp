SV++ Studio Verification Architecture: Deterministic GUI/CLI Testing Blueprint and High-Impact Feature Roadmap

Unifying SV++ Studio’s test automation harness with its GUI↔CLI remote-control architecture solves two engineering problems with a single abstraction. By exposing every workbench action through a typed, deterministic Command and Control Bus—backed by the embedded C++23 DriverServer, compatible with the open Waveform Control Protocol (WCP), and bridged across macOS App Sandbox boundaries via an App Group UNIX domain socket—you eliminate brittle DOM-coupled tests while simultaneously unlocking sv++ studio <subcommand> scripting, headless waveform rendering, and verifiable AI debug playbooks.

To keep end-to-end tests fast and low-flake across React 19, Dockview, CodeMirror 6, HTML5 Canvas2D, and AppKit WKWebView, SV++ Studio should evolve from its current Vitest and monolithic CDP script baseline into a four-tier verification pyramid. Tier 1 pushes pure C++23 kernel checks, CodeMirror EditorState transactions, and a retained Canvas2D display-list (paired with a NaN coordinate trap) into sub-second unit suites. Tier 2 runs isolated Playwright Test specs exercising authentic pointer drags, focus traps, and controllable HTTP SSE agent streams. Tier 3 quarantines cross-OS visual regression in version-pinned Playwright Docker containers alongside CLI↔GUI differential parity checks and fast-check/Bombadil model-based fuzzing. Tier 4 adds a thin macOS XCUITest and Linux WebKitGTK native chrome gate covering App Sandbox bookmarks, NSOpenPanel, NSMenu, and the 38px transparent titlebar.

On the product roadmap, Siemens verification fact sheets citing the 2018 and 2022 Wilson Research Group Verification Studies report that design and verification engineers spend from almost 40% (2018) to 47% (2022) of total project time debugging. Accordingly, SV++ Studio’s next wave of features should attack root-cause turnaround time directly: App-Group CLI attach and remote control, canonical .svpp-session and .gtkw interchange, sandboxed WebAssembly protocol decoders, Verdi-style Active Driver and Load tracing with inline RTL value annotation, native SVA and UPF waveform track overlays, golden-vs-actual waveform diffing, UVM Topology and RAL inspection, and closed-loop AI debug playbooks verified deterministically by sv++.

Three evidence caveats calibrate the analysis below. First, the debug-time figures cited above come from vendor fact sheets summarizing Wilson Research Group studies, and the October 2026 Columbia/Google BTTF benchmark (95.33% execution accuracy across 150 RTL waveform queries) is reported via trade-press coverage rather than an independent reproduction. Second, internal source implementations for Zed’s GPUI test scheduler, Cursor’s proprietary UI test harness, and the full BTTF agent schema were not publicly accessible; recommendations for deterministic scheduling and agent tooling therefore synthesize verified documentation from VS Code’s PlaywrightDriver, JetBrains’ Remote Driver SDK, Surfer’s WCP and snapshot suite, Playwright’s clock and SSE patterns, and Tencent’s open-source wave-mcp. Third, concrete performance budgets and roadmap durations in Part 1.7 and Part 3 represent recommended engineering targets for SV++ Studio to calibrate against its own hardware fixtures rather than empirical industry benchmarks.

Part 1: Designing and Implementing an Extensive GUI and GUI/CLI Test Suite

Modern IDE, canvas, and EDA workbenches avoid flaky UI suites by separating state orchestration from input fidelity. Rather than clicking through fifteen nested menus to establish a debugging scenario, production suites at VS Code, JetBrains, Zed, and Surfer arrange complex preconditions programmatically via typed internal drivers, exercise the specific feature under test through authentic pointer and keyboard events, and assert against structured state models alongside geometry and visual invariants.

1.1 Testability Architecture and the Unified Automation Bus

VS Code’s test/automation framework provides a proven blueprint for desktop-plus-web workbenches. It separates the smoke-test runner (test/smoke/src/main.ts, managing CLI flags, temporary test-data paths, logging, and CI sharding) from an automation library (test/automation/src/) built around IWindowDriver, PlaywrightDriver, and a Code lifecycle wrapper. Code wraps PlaywrightDriver in a JavaScript Proxy that logs every method call and argument, abstracts Electron versus browser window operations (such as resizeWindow and getAllWindows), clears stale CDP sessions during switchToWindow, and enforces teardownAll cleanup on process exit. JetBrains applies a similar remote-control split via intellij-ide-starter and platform/remote-driver/test-sdk, with embedded JCEF webviews historically driven through JBCEFFixture in its Remote Robot framework. Zed compiles deterministic UI test support directly into its framework via #[gpui::test] and TestAppContext, while Surfer uses message-driven image snapshot tests (snapshots.sh and egui_kittest), repeatable .sucl command scripts for performance profiling, and the Waveform Control Protocol (WCP) for external remote control.

For SV++ Studio, the highest-leverage architectural decision is to unify all three external and internal control paths onto a single Studio Command Bus backed by C++23 DriverServer. Interactive React components (⌘K Command Center, menus, toolbars), automated Playwright tests, and the sv++ studio CLI/MCP server all dispatch the same typed commands, eliminating parallel test-only shims that drift from production behavior.

Enforcing a strict Arrange–Act–Assert separation keeps tests both fast and faithful to real user interactions:

1. Arrange via StudioCommandBus: Loading a fixture VCD/FST, resetting Dockview to a named layout, adding 20 signals, or jumping to t = 85000ps runs programmatically through the typed command registry exposed over DriverServer JSON-RPC and—when launched with --enable-test-bus—on window.__SVPP_STUDIO__.

2. Act via Real User Input: The specific feature under test (dragging a Dockview tab, zooming the Canvas2D waveform with a wheel gesture, invoking ⌘K, dragging signals from the hierarchy tree) is driven exclusively through authentic Playwright pointer and keyboard events (page.mouse.*, page.keyboard.*) so browser event propagation, focus traps, hit-testing, and CSS hit targets are exercised directly.

3. Assert via Typed State and Accessibility Contracts: Assertions verify both user-facing accessibility contracts (getByRole, toBeFocused) and deterministic internal snapshots (Dockview toJSON(), CodeMirror EditorState, Canvas2D DisplayList, and DriverServer kernel state).

Because sv++ compiles with -std=c++23 -fno-exceptions -fno-rtti, the C++23 DriverServer command router should rely on std::expected and flat function-pointer dispatch tables rather than polymorphic RTTI or exception unwinding:

[cpp]
// apps/svpp-studio/core/studio_command_router.hpp (C++23, -fno-exceptions -fno-rtti)
#pragma once
#include <cstdint>
#include <expected>
#include <string>
#include <string_view>
#include <unordered_map>

enum class RpcErrorCode : int32_t {
  InvalidParams  = -32602,
  MethodNotFound = -32601,
  SimulationBusy = -32001,
  SandboxDenied  = -32002,
};

struct RpcError {
  RpcErrorCode code;
  std::string message;
};

using RpcResult = std::expected<std::string, RpcError>; // Serialized JSON payload
using CommandFn = RpcResult(*)(class StudioController&, std::string_view params_json);

class StudioCommandRouter {
public:
  void register_cmd(std::string_view method, CommandFn fn) {
    handlers_.emplace(std::string(method), fn);
  }

  [[nodiscard]] RpcResult dispatch(StudioController& ctrl,
                                   std::string_view method,
                                   std::string_view params_json) const {
    auto it = handlers_.find(std::string(method));
    if (it == handlers_.end()) {
      return std::unexpected(RpcError{RpcErrorCode::MethodNotFound, "Unknown method"});
    }
    return it->second(ctrl, params_json);
  }

private:
  std::unordered_map<std::string, CommandFn> handlers_;
};


On the TypeScript side, mirror VS Code’s Code wrapper by exposing a narrow, read-heavy inspection handle on window.__SVPP_STUDIO__ (compiled out or disabled by default in Mac App Store release builds), wrapped in a Playwright fixture (StudioDriver) that logs every proxied action into Playwright’s Trace Viewer alongside DOM snapshots and network timelines.

1.2 The SV++ Studio Four-Tier Test Pyramid Matrix

Your existing baseline—Vitest unit tests, a real-Chromium CDP script (e2e_browser_test.mjs) validating ~50 features and ~80 layout geometry invariants, and a 6-stage C++23 CTest/clang-tidy/ASan/TSan gate—already provides stronger structural discipline than most desktop EDA tools. Scaling to complex multi-step workflows without quadratic CI runtime or flake growth requires decomposing e2e_browser_test.mjs into focused, parallel Playwright Test specs with strict per-test data ownership, while shifting deterministic math, editor transactions, and Canvas2D geometry assertions down into fast Tier 1 unit suites.

Layer and Runner	What Belongs Here	What Does Not Belong Here	Critical Configuration Rule
Tier 1A: C++23 CTest + ASan/TSan/clang-tidy	Simulator kernel, FST/VCD writer, UCIS coverage, SVA, UPF 3.1, DriverServer JSON-RPC/WCP router, Active Driver graph math	UI layout, CSS rendering, pointer gestures	Keep existing 6-stage gate; add fuzz targets for the WCP/JSON-RPC parser
Tier 1B: Vitest (Node / jsdom)	Coordinate-to-time bijections, C1/C2 delta math, bus radix/X/Z formatters, .gtkw parser/serializer, CodeMirror EditorState transactions, Canvas2D DisplayList assertions	Real drag-and-drop, focus traps, ResizeObserver, visual screenshots	Never rely on jsdom for layout rects or getContext("2d") fidelity
Tier 2: Playwright Test (Real Chromium + Isolated Workers)	Dockview drag/split/close/sash/persistence, hierarchy→waveform DnD, portal menus, ⌘K focus traps, controllable SSE agent streams, ~80+ layout geometry invariants	Cross-OS pixel baselines (macOS vs. Linux); AppKit NSOpenPanel	Set explicit actionTimeout (e.g., 5s) and expect.timeout (5s); ban waitForTimeout; shard across CI workers
Tier 3A: Docker Visual Regression (mcr.microsoft.com/playwright)	Canvas2D digital/analog/SVA/UPF visual snapshots (toHaveScreenshot), light/dark theme checks, DPR 1× and 2× baselines	Functional logic assertions (too slow to triage from pixels alone)	Pin Playwright Docker image version with reducedMotion: 'reduce' and animations: 'disabled'
Tier 3B: Differential and Model-Based Fuzzing	sv++ CLI vs. StudioController parity; fast-check asyncModelRun and Antithesis Bombadil UI fuzzers; CDP memory/FPS budgets	Flaky timing-dependent assertions	Log and persist every fuzzer seed on failure for deterministic replay
Tier 4: Native Host (macOS XCUITest + Linux WebKitGTK)	38px transparent titlebar drag, NSMenu accelerators, App Sandbox NSOpenPanel + security-scoped bookmarks, WKWebView boot sanity, WebKitGTK WebDriver smoke	Deep React/Canvas feature testing (already covered in Tiers 1–3)	Query WKWebView via semantic ARIA labels rather than accessibilityIdentifier

Architectural Decision—Playwright Test vs. Vitest Browser Mode: Although Vitest Browser Mode can drive Chromium through Playwright, keep Tier 2 E2E and visual suites on native @playwright/test, reserving Vitest strictly for fast Tier 1 unit and state tests. Unlike Playwright Test, Vitest Browser Mode does not isolate a fresh browser context per test (sharing state within files and potentially leaking localStorage or cookies across files in recent versions), does not reset pointer position or hover state between tests, and lacks native Playwright’s mature toHaveScreenshot() workflow (Vitest 4.x visual mode remains beta) and integrated Trace Viewer.

1.3 Real-Pointer and Complex State Machine Testing

Workbench interactions such as Dockview grid mutations, multi-signal drag-and-drop, React portal menus, and keyboard focus traps defeat naive DOM click scripts because they depend on multi-event pointer state machines, ResizeObserver callbacks, and strict document.activeElement contracts.

Dockview Tab Dragging, Splitting, Closing, Sash Resizing, and Persistence

Dockview exposes a programmatic API alongside built-in drag-and-drop, and four of its behaviors directly govern deterministic testing. First, Dockview defaults to a ResizeObserver for container sizing; in isolated layout or viewport-sweep checks, pass disableAutoResizing={true} and drive api.layout(width, height) synchronously, asserting api.width and api.height immediately. In full E2E runs with auto-resizing active, resize via page.setViewportSize() and wait for an onDidLayoutChange callback whose reasons set includes 'geometry'. Second, configuring proportionalLayout={false} adopts VS Code splitter semantics—handing container resize deltas to the last group in each row or column while keeping user-positioned sidebars fixed until minimumSize or maximumSize bounds engage. Test sash bounds explicitly by dragging a splitter past the viewport edge and verifying that every group clamps strictly within [minimumSize, maximumSize] without producing zero-area or overlapping panes.

Third, cover tab closing and edge-group lifecycle explicitly: closing the active tab in a multi-tab group must transfer focus and active-panel status to an adjacent tab without leaking Canvas2D rAF loops or CodeMirror listeners, and removing the last panel from a Dockview edge group must automatically collapse that edge strip (and re-expand it when a new panel is docked back). Fourth, historically calling api.fromJSON(saved) destroyed and recreated every panel, wiping Canvas2D backing stores, scroll offsets, and editor undo history. Always persist and restore layouts using api.fromJSON(layout, { reuseExistingPanels: true }), verifying across reload tests that serialized toJSON() structures match, existing canvas and CodeMirror instance IDs survive intact, and debounced onDidLayoutChange saves never drop the final state during rapid consecutive splits.

Reliable Pointer Drag-and-Drop (Dockview Tabs and Hierarchy-to-Waveform)

Single-step drag helpers routinely flake across Chromium and WebKit because browsers require at least two pointer-move events over the drop target to reliably dispatch dragover and activate drop-zone overlays. Standardize a Playwright pointer helper using interpolated steps and a double-hover contract:

[typescript]
// tests/e2e/helpers/pointer.ts
import { Locator, Page } from '@playwright/test';

export async function dragWithHoverContract(
  page: Page,
  source: Locator,
  target: Locator,
  offset: { dx: number; dy: number } = { dx: 0, dy: 0 }, // e.g., Dockview split-edge offset
  steps = 12
): Promise<void> {
  const srcBox = await source.boundingBox();
  const dstBox = await target.boundingBox();
  if (!srcBox || !dstBox) throw new Error('Drag source or target has null boundingBox');

  const sx = srcBox.x + srcBox.width / 2;
  const sy = srcBox.y + srcBox.height / 2;
  const tx = dstBox.x + dstBox.width / 2 + offset.dx;
  const ty = dstBox.y + dstBox.height / 2 + offset.dy;

  await page.mouse.move(sx, sy);
  await page.mouse.down();
  // Interpolated steps ensure Dockview / HTML5 dragstart thresholds engage reliably
  await page.mouse.move(tx, ty, { steps });
  // Second move over target guarantees dragover fires across Chromium & WebKit
  await page.mouse.move(tx + 1, ty, { steps: 2 });
  await page.mouse.up();
}


Apply this helper across three high-risk pointer workflows: dragging a Dockview tab header onto the right-edge split zone of the Waveform pane (asserting Dockview’s drop overlay appears before mouse.up(), api.groups.length increments, and zero panes overlap); selecting multiple hierarchy signals via Click and Shift+Click and dragging the multi-selection into a waveform signal group (verifying insertion order and intact group nesting); and testing external .vcd/.fst/.gtkw file drops with Playwright 1.60+’s locator.drop({ files: [...] }). Because locator.drop() dispatches dragleave and throws an error whenever the target’s dragover listener fails to call event.preventDefault(), it validates the real drop-zone event contract rather than bypassing it through hidden inputs.

Portal Context Menus, Focus Traps, and ⌘K Command Center

Keyboard operability and focus restoration regressions slip past both DOM checks and axe-core accessibility scans, which cannot evaluate live focus movement. Encode explicit keyboard contracts for every overlay. From a focused CodeMirror 6 editor, trigger Meta+KeyK on macOS or Control+KeyK on Linux, assert expect(commandDialog).toBeVisible() and expect(searchInput).toBeFocused(), type a fuzzy query, step through results with ArrowDown/ArrowUp, and confirm both terminal paths: pressing Enter executes the command and shifts focus cleanly to the target pane, whereas pressing Escape dismisses the palette and restores document.activeElement to the exact CodeMirror 6 editor that held focus before ⌘K.

For modal dialogs (such as Export Session or Conditional Breakpoint editors), assert that Tab and Shift+Tab cycle strictly inside the dialog without escaping into background Dockview panes, and guard against the common trap where Escape listeners bound inside a dialog fail unless focus sits inside the dialog first. For React portal context menus, right-click (click({ button: 'right' })) near the bottom-right edge of the viewport on the last waveform row and assert that the portal repositions itself wholly within [0, viewport.width] × [0, viewport.height] with zero clipping, responds to arrow navigation, and closes on outside click or Escape.

1.4 HTML5 Canvas2D Digital Waveform Verification

Checking only that an HTML5 <canvas> is "non-blank" misses almost every hardware verification bug—inverted bits, off-by-one cursor timestamps, missing X/Z hatching, and overlapping bus labels all render non-blank pixels. Conversely, relying solely on pixel screenshots makes failure triage opaque and brittle across operating systems. Borrowing from Figma’s scene-graph contract validation, Konva’s stage/scene-graph testing, and the W3C Canvas2D Display List Object model, split your waveform renderer into two deterministic stages: a pure buildWaveformScene(viewport, camera, tracks, signalData, cursors, markers, colorOverrides) function returning a serializable WaveformDisplayList (containing exact StepPath, BusPolygon, XZHatchRect, TextLabel, CursorLine, and MarkerBand primitives with UTF-8 strings, color tokens, and bounding boxes), followed by a thin imperative paintWaveformScene(ctx, displayList) loop.

Silent NaN/Infinity Trap (W3C Canvas2D Hazard)

Per the W3C Canvas 2D Context specification, any method call receiving a NaN or Infinity numeric argument is silently ignored without throwing an exception. During extreme zoom-in (<1 ps/px), zero-width Dockview pane collapses, or single-timestamp VCD files (t_min === t_max), a divide-by-zero silently erases traces while producing zero console errors. Wrap CanvasRenderingContext2D in a validating Proxy during dev and test builds and enforce nanViolations.length === 0 as a continuous invariant:

[typescript]
// apps/svpp-studio/src/waveform/testing/validatingCanvasProxy.ts
export interface CanvasAuditStats {
  drawCalls: number;
  nanViolations: Array<{ method: string; args: unknown[] }>;
}

export function createValidatingContext(
  realCtx: CanvasRenderingContext2D,
  stats: CanvasAuditStats
): CanvasRenderingContext2D {
  return new Proxy(realCtx, {
    get(target, prop, receiver) {
      const value = Reflect.get(target, prop, receiver);
      if (typeof value !== 'function') return value;
      return (...args: unknown[]) => {
        stats.drawCalls++;
        for (const arg of args) {
          if (typeof arg === 'number' && !Number.isFinite(arg)) {
            stats.nanViolations.push({ method: String(prop), args });
          }
        }
        return value.apply(target, args);
      };
    },
  });
}


Mathematical and Semantic Display-List Invariants (Tier 1 Vitest)

Because buildWaveformScene is pure TypeScript, Tier 1 Vitest can assert deep waveform semantics in milliseconds without launching a browser. Verify coordinate-to-time bijections (|timeToX(xToTime(x)) - x| < 1e-6 and monotonicity t1 < t2 => timeToX(t1) <= timeToX(t2)) across extreme zoom ranges (1e-3 to 1e12 ps/px). Verify mixed-height row hit-testing (1× digital, 4× analog, expanded bus bits, collapsed groups) so yToTrack(trackCenterY(i)) === tracks[i].id and out-of-bounds clicks return null. Verify signed C2 - C1 cursor delta formatting across fs/ps/ns/us/ms scales and exact earliest-X landing for Next-X origin jumps. On 4-state buses transitioning 32'hDEAD_BEEF → 32'h0000_XXXX → 32'hZZZZ_ZZZZ, assert that DisplayList emits exact radix strings (hex, signed/unsigned dec, bin, ASCII), elides text cleanly when polygon width falls below label width (zero edge overlap), applies distinct X hatching and Z mid-rail geometry, and respects VaporView-style 1–6 per-signal color overrides while honoring non-0/1 color retention rules (analogous to GTKWave’s keep_xz_colors).

Deterministic rAF Camera Settling vs. prefers-reduced-motion

Smooth inertia zoom/pan loops driven by requestAnimationFrame cause mid-flight visual diff flakes whenever captures land milliseconds apart. Solve this on two complementary tracks. First, honor window.matchMedia('(prefers-reduced-motion: reduce)').matches inside the Canvas2D camera controller so zoom, pan, and cursor-jump transitions snap directly to their terminal coordinates in one frame; run functional and visual regression projects with test.use({ reducedMotion: 'reduce' }). Second, verify the smooth inertia physics itself in a dedicated Playwright spec configured with reducedMotion: 'no-preference' and await page.clock.install(). Because Playwright’s page.clock virtualizes requestAnimationFrame alongside Date and setTimeout, tests can step virtual animation frames deterministically, verify monotonic convergence toward the target viewport, and confirm the rAF loop halts cleanly once velocity drops below epsilon.

Flake-Free Visual Diffing Across macOS Retina and Linux Headless Chrome

Font rasterization (CoreText on macOS vs. FreeType/Skia on Linux), sub-pixel anti-aliasing, and device pixel ratios (DPR = 2 on Retina vs. DPR = 1 on CI Linux) cause raw macOS PNG baselines to fail on Linux CI. While commercial AI perceptual-diff services such as Applitools Eyes filter anti-aliasing noise across browsers, they introduce external pricing and cloud dependencies unnecessary for deterministic EDA trace rendering. Instead, run Playwright’s built-in expect(canvasLocator).toHaveScreenshot(...) exclusively inside a version-pinned official Playwright Docker image (mcr.microsoft.com/playwright:v1.xx.x) shared by local macOS developers and Linux CI. Serve a bundled WOFF2 monospace font from Vite, await document.fonts.ready before painting, mask volatile chrome such as wall-clock durations ({ animations: 'disabled', mask: [...] }), and run two explicit Playwright viewport projects (deviceScaleFactor: 1 and deviceScaleF[span_140](start_span)[span_140](end_span)[span_143](start_span)[span_143](end_span)actor: 2) to catch Retina backing-store scaling defects (canvas.width = cssWidth * dpr) on Linux CI.

1.5 AI Agent / Copilot Streaming and Tool-Call Testing

Testing the Antigravity-style Copilot pane (local Ollama / MCP streaming tool calls, causal-cone jumps, and inline CodeMirror 6 RTL diffs) requires a genuinely incremental transport. A major Playwright anti-pattern is mocking SSE streams with page.route() and route.fulfill(): route.fulfill() buffers and delivers the complete body atomically, making it impossible to verify that incremental tokens render in order, that an active tool pill persists while the stream remains open, that clicking Cancel aborts the live connection, or that native EventSource reconnection transmits Last-Event-ID.

Own a lightweight Node http.createServer inside a Playwright worker fixture bound to 127.0.0.1:0. Flush Content-Type: text/event-stream and Cache-Control: no-cache headers immediately without a Content-Length header, and expose imperative controls (send, sendHeartbeat, abortFromServer, wasClientAborted) directly to each spec:

[typescript]
// tests/e2e/fixtures/mockSseFixture.ts
import http from 'node:http';
import { test as base } from '@playwright/test';

export interface StreamController {
  waitForClient(): Promise<{ headers: http.IncomingHttpHeaders; body: string }>;
  send(event: string, data: unknown, id?: string): void;
  sendHeartbeat(): void;
  end(): void;
  abortFromServer(): void;
  wasClientAborted(): boolean;
}

export const test = base.extend<{ mockAgent: { url: string; stream: StreamController } }>({
  mockAgent: async ({}, use) => {
    let activeRes: http.ServerResponse | null = null;
    let clientAborted = false;
    let resolveClient!: (info: { headers: http.IncomingHttpHeaders; body: string }) => void;
    let clientPromise = new Promise<{ headers: http.IncomingHttpHeaders; body: string }>(
      (r) => (resolveClient = r)
    );

    const server = http.createServer((req, res) => {
      let body = '';
      req.on('data', (chunk) => (body += chunk));
      req.on('end', () => {
        clientAborted = false;
        activeRes = res;
        res.writeHead(200, {
          'Content-Type': 'text/event-stream',
          'Cache-Control': 'no-cache',
          Connection: 'keep-alive',
          'Access-Control-Allow-Origin': '*',
        });
        res.flushHeaders(); // Required so the browser opens the stream before frame 1
        req.on('close', () => { clientAborted = true; });
        resolveClient({ headers: req.headers, body });
      });
    });

    await new Promise<void>((r) => server.listen(0, '127.0.0.1', r));
    const addr = server.address() as { port: number };

    const stream: StreamController = {
      waitForClient: () => clientPromise,
      send(event, data, id) {
        if (!activeRes) throw new Error('No active SSE client');
        if (id) activeRes.write(`id: ${id}\n`);
        activeRes.write(`event: ${event}\n`);
        activeRes.write(`data: ${JSON.stringify(data)}\n\n`);
      },
      sendHeartbeat() { activeRes?.write(': heartbeat\n\n'); },
      end() { activeRes?.end(); activeRes = null; },
      abortFromServer() {
        activeRes?.destroy();
        activeRes = null;
        clientPromise = new Promise((r) => (resolveClient = r));
      },
      wasClientAborted: () => clientAborted,
    };

    await use({ url: `http://127.0.0.1:${addr.port}`, stream });
    server.close();
  },
});


With this controllable transport, verify four end-to-end invariants across Tier 1 and Tier 2. First, emit event: tool_start (e.g., trace_x on top.alu.res at 42000ps), assert the in-progress execution pill stays visible across : heartbeat comments with zero UI flicker, then emit event: tool_result and confirm clicking the completed pill centers the Causal Cone schematic on the returned node and snaps waveform cursor C1 to 42000ps. Second, unit-test CodeMirror 6’s inline RTL diff extension directly in Tier 1 Vitest using immutable EditorState updates (const next = state.update({ effects: proposeDiffEffect.of(hunk) }).state), asserting that Decoration.replace and Decoration.widget ranges map cleanly across edits and that an EditorState.transactionFilter prevents conflicting edits inside a pending diff hunk instead of reverting post-dispatch and risking update loops. Third, verify all three terminal diff actions in Playwright: Apply writes the exact patched RTL, clears decorations, and lets a single ⌘Z Undo atomically restore the original document; Reject leaves the document bit-for-bit unchanged with clean dirty status; and Stop/Cancel aborts the live socket (stream.wasClientAborted() === true) while keeping partial markdown intact. Fourth, force abortFromServer() mid-tool-call and verify that an error/timeout toast appears with a working retry affordance without wiping the user’s prompt draft.

1.6 GUI ↔ CLI ↔ C++23 Kernel Parity and Native macOS WKWebView Testing

Because SV++ Studio embeds the same C++23 simulator kernel behind StudioController and DriverServer, parity bugs arise when GUI sessions reuse simulator instances across reloads, apply slightly different elaboration defaults, or flush FST buffers asynchronously. A Tier 3 Differential Parity Harness should execute a shared corpus of IEEE 1800-2023 SystemVerilog, SystemC 3.0, UPF 3.1, and SVA designs across two paths: a clean CLI reference run (sv++ run ... --fst cli.fst --ucis cli.ucis --bp "top.dut:42" --dump-state cli_state.json) and a headless DriverServer + StudioController run (both direct RPC and driven by headless Chromium via StudioCommandBus). Assert canonical equivalence across four outputs—FST value-change stream digests (normalizing header timestamps), exact breakpoint hit (file, line, sim_time, delta_cycle) tuples, UCIS coverage bin counts, and Active Driver / Causal Cone node sets—and repeat the Studio path across three consecutive hot-reload cycles on one StudioController process to expose leaked static kernel state or unclosed file descriptors.

Playwright cannot exercise the native AppKit shell in apps/svpp-studio/host/host_macos.mm, and App Sandbox restrictions (com.apple.security.app-sandbox) only enforce inside a signed, sandboxed .app bundle. Pair Obj-C++ XCTest unit hooks (directly exercising WKScriptMessageHandler, URLByResolvingBookmarkData, startAccessingSecurityScopedResource(), stale-bookmark detection, and balanced stopAccessingSecurityScopedResource()) with a narrow macOS XCUITest suite running on Apple Silicon CI runners covering five native boundaries:

1. 38px Transparent Titlebar Drag: Record window.frame.origin, drag inside the draggable titlebar strip by (+120, +60), and assert window.frame.origin translates identically without blocking clicks on adjacent React titlebar buttons.

2. NSMenu Accelerators: Invoke native menu items (File → Open Project..., Simulation → Run, View → Command Center) via both menu bar clicks and ⌘ shortcuts, verifying command delivery to StudioController.

3. NSOpenPanel and Security-Scoped Bookmark Persistence: Open the native file sheet via NSOpenPanel, select a fixture directory outside the sandbox container, verify sv++ reads the RTL cleanly, relaunch SV++ Studio.app, and confirm the persisted com.apple.security.files.bookmarks.app-scope bookmark reopens the workspace with zero permission prompts.

4. Zero sandboxd Violation Gate: Inspect macOS unified system logs (log stream / Console.app filtering sandboxd and deny entries for the SV++ Studio process) and fail CI if any unexpected Seatbelt denial occurred during the run.

5. WKWebView ARIA Smoke Boundary: Because XCUITest interacts with WKWebView DOM nodes through the macOS Accessibility Tree—where HTML elements resolve reliably by accessibility label/role rather than accessibilityIdentifier—annotate primary workbench landmarks (role="region" aria-label="Waveform Viewer", aria-label="Command Center") so XCUITest can confirm live WebKit boot without duplicating Tier 2 Playwright tests.

On Linux, enable WebKitGTK’s built-in WebDriver automation support in a headless Xvfb/Wayland CI job running a focused 5-test smoke suite (boot, Canvas2D paint, SSE stream, file load, resize) to catch WebKit-versus-Chromium layout and Canvas2D differences prior to release.

1.7 Model-Based UI Fuzzing and Performance Budgets

Hand-crafted E2E scripts seldom uncover multi-actor races such as splitting a Dockview pane mid-FST-reload, toggling themes during a Canvas2D wheel-zoom storm, or closing an RTL tab while a Copilot diff widget is mounted. Build a Tier 3 state-machine fuzzer using fast-check’s model-based testing engine (fc.commands + fc.asyncModelRun) over Playwright, and consider pairing it in nightly runs with Antithesis Bombadil, an open-source property-based web UI fuzzer that autonomously explores application states while checking temporal correctness properties. Model a compact abstract workbench state (openPanels, theme, zoomLevel, activeSignals, simRunning) with weighted actions (TogglePanel, SplitRandomPane, CloseRandomTab, SwitchTheme, WheelZoomStorm, PanWaveform, CycleSignalColor1to6, JumpNextX, HotReloadFST, OpenAndEscapeCmdK).

After every fuzzer step, execute a fast Continuous Invariant Oracle extending your existing ~80 geometry invariants: zero pageerror or console.error events and zero HTTP 5xx RPC responses; every visible Dockview panel satisfies width >= minWidth && height >= minHeight with zero sibling overlap (intersectionArea === 0), zero clipped header/toolbar controls, and zero NaN/Infinity rects; window.__SVPP_STUDIO__.canvasAudit.nanViolations.length === 0; and dockviewApi.toJSON() serializes cleanly. Whenever a violation occurs, fast-check shrinks the failing trace to a minimal deterministic command sequence and prints the exact seed.

For performance regression gating, adopt Surfer’s benchmarking pattern: expose a test-only "Continuous Redraw" (disableRenderCache) switch in the Canvas2D viewer so frame timings capture genuine paint cost rather than cached idle redraws, and run scripted stress benchmarks via CDP Performance.getMetrics and requestAnimationFrame delta histograms. The table below proposes initial regression budgets to calibrate against your reference CI runner hardware:

Stress Scenario	Metric Tracked	Proposed Initial Target Budget
1,000-Signal Pan/Zoom Storm (200 wheel/drag frames, render cache off)	Canvas2D frame time P95 / P99	P95 ≤ 12 ms, P99 ≤ 16.6 ms (sustained 60 FPS)
50× Rapid Pane Toggle + Theme Switch Fuzz	CDP JSHeapUsedSize delta after forced GC	≤ 15 MB net growth (catches leaked Canvas/CodeMirror/ResizeObserver listeners)
100× FST Hot-Reload Cycle	C++23 DriverServer RSS and open FD count	Flat RSS (±5%) and constant FD count (catches FST handle leaks)
Cold Studio Boot to First Waveform Paint	Navigation start to waveforms_painted mark	≤ 800 ms on reference 10 MB FST fixture

1.8 Common Flakiness Traps and Anti-Patterns to Avoid

Flakiness Trap / Anti-Pattern	Root Cause	Concrete Fix for SV++ Studio
waitForTimeout(N) fixed sleeps	Races slow CI runners and wastes time on fast machines	Wait on explicit signals: expect(locator).toBeVisible(), onDidLayoutChange, or waveforms_loaded
Unlimited default actionTimeout	Playwright defaults test timeout to 30s and action timeout to unlimited, masking broken controls as slow worker timeouts	Configure actionTimeout: 5_000, expect: { timeout: 5_000 }, and timeout: 30_000 in playwright.config.ts
Single mou[span_193](start_span)[span_193](end_span)se.move() for drag-and-drop	Browsers require ≥2 pointer moves over the drop target to fire dragover	Use dragWithHoverContract (steps: 12 + double-hover)
page.route() / route.fulfill() for SSE	Buffers and delivers the full body atomically; cannot test open-stream pills, heartbeats, or cancellation	Use controllable Node HTTP SSE worker fixture with res.flushHeaders()
Cross-OS pixel diffs (macOS vs. Linux)	CoreText vs. FreeType font/AA and Retina DPR mismatch	Run toHaveScreenshot exclusively inside pinned mcr.microsoft.com/playwrig[span_112](start_span)[span_112](end_span)ht Docker images
rAF inertia active during snapshots	Capturing mid-interpolation frames varies by milliseconds	Honor pr[span_113](start_span)[span_113](end_span)efers-reduce[span_157](start_span)[span_157](end_span)[span_159](start_span)[span_159](end_span)d-motion: reduce in the camera controller; test inertia separately with page.clock
Vitest Browser Mode for multi-test E2E	Shares browser context/localStorage across tests and does not reset pointer/hover position	Keep E2E/visual suites in native @playwright/test with per-test context isolation
Calling dockview.fromJSON() without panel reuse	Destroys and remounts Canvas2D and CodeMirror instances, wiping state	Pass { reuseExistingPanels: true }
Unchecked Canvas2D coordinate math	W3C Canvas2D spec silently ignores NaN/Infinity arguments without throwing	Install validating Canvas2D Proxy in test/dev builds to fail immediately on non-finite coordinates
Shared fixtures or fixed ports under parallelism	Parallel Playwright workers overwrite FST/session files or collide on ports	Allocate isolated temp dirs and 127.0.0.1:0 ports per worker fixture

Part 2: High-Impact GUI and GUI/CLI Features to Implement Next in SV++ Studio

Commercial EDA environments—Synopsys Verdi, Siemens Questa Visualizer, and Cadence SimVision—command enterprise adoption because they tightly fuse compiled design semantics, bidirectional cross-probing, UPF/SVA/UVM overlays, and scriptable CLI/Tcl automation. In parallel, modern open-source tools—Surfer, VaporView, and Tencent’s wave-mcp—have established new expectations for WCP remote interoperability, sandboxed WebAssembly translators, clickable terminal links, and unified MCP+CLI tool surfaces. Because sv++ already owns the entire vertical stack (sub-millisecond IEEE 1800-2023 / SystemC 3.0 / UPF 3.1 compilation and simulation plus a native workbench), SV++ Studio can deliver commercial-grade semantic debugging without commercial startup latency or licensing friction.

Capability Domain	Commercial Reference (Verdi / Visualizer / SimVision)	Open-Source Reference (Surfer / VaporView / wave-mcp)	SV++ Studio Strategic Advantage
Remote Control and Scripting	Tcl consoles, wvOpenFile reload aliases, SimVision batch scripts	WCP v0 over TCP/WS (Surfer & VaporView); .sucl scripts; wave-mcp query --json	Single C++23 DriverServer speaking both WCP v0 and SV++ JSON-RPC/MCP, auto-exposing CLI subcommands
Protocol / Value Decoding	Built-in transaction analyzers and enum tables	Surfer Extism WASM sandboxed translators; legacy GTKWave filter processes	Sandboxed WASM translators + built-in AXI4/APB/FSM/RISC-V decoders with zero subprocess fork bugs
Root-Cause Tracing	Verdi nTrace Active Driver (UPF-aware) + TFV; Visualizer TimeCone and Biometric Search	wave-mcp active_drivers / trace_x via pyslang + FST	Live in-memory C++23 AST/netlist (zero separate KDB compile lag) powering instant Active Driver/Load + inline RTL values
Waveform Diffing	SimVision SimCompare (red spans + mismatch list snapping C1/C2); Verdi Compare Groups	wave-mcp diff_waveforms ranking first divergence	Sub-millisecond C++23 FST diff engine feeding both Canvas2D red overlays and AI root-cause agents
SVA, UPF, and UVM Views	Visualizer UPF overlay, SVA replay, UVM class/objection/RAL debug, Coverage Debug Mode	Largely absent in GTKWave/Surfer/VaporView	Native UPF 3.1 + SVA + UCIS already inside sv++ kernel—major differentiation over open-source viewers

2.1 CLI ↔ Studio Control, Sandbox-Safe IPC, and Session Interchange

Verification architects spend most of their day in terminal build loops (make, cocotb/pytest, regression runners) and open a GUI to investigate specific failures. Treating sv++ and SV++ Studio as two views onto one live session eliminates context-switching overhead. Following wave-mcp’s pattern of generating CLI subcommands directly from typed MCP/RPC tool schemas (human-readable by default, --json for CI scripts), expose three primary entry points:

1. Live Attach and Hot Reload (sv++ run ... --studio, sv++ attach): Recompile and simulate in sub-millisecond C++23, then launch or hot-reload the active Studio window while preserving signal groups, radices, color overrides, and markers—removing Verdi’s manual Shift+L reload step.

2. Remote CLI Control (sv++ studio <subcommand>): Drive an active Studio session—or spin up a headless offscreen render worker in CI—via sv++ studio open <file.sv>[:line], add-signals <scope-or-glob> [--recursive] [--group <name>] [--color 1..6], cursor <time> [--c2 <time>] [--zoom-window <start:end>], sim <run|step|continue|rewind>, snapshot --out <wave.png|wave.svg> [--width 1600 --theme dark] (deterministic visual artifacts for PR comments and bug tickets), and export-session / import-gtkw.

3. Native WCP v0 Interoperability: Implement the core Waveform Control Protocol v0 commands (load, get_item_list, add_items with recursive: true, set_item_color, cursor_set, goto_cursor, marker_set, marker_remove) and events (waveforms_loaded, cursor_set, driver/load events) inside DriverServer so external editors (VS Code, Cursor, Neovim) and third-party WCP tools interoperate natively.

Critical macOS App Sandbox IPC Architecture

Mac App Store distribution requires com.apple.security.app-sandbox. Although loopback HTTP/SSE works under com.apple.security.network.server and com.apple.security.network.client, exposing an unauthenticated localhost HTTP server to external CLI/MCP callers allows any local process or user account on the Mac to inspect or mutate the workbench. Equally important, 2026 macOS sandbox engineering reports document that Mach/XPC services inside an App Group can connect cleanly during Xcode debugging yet silently fail in TestFlight and Dock-launched builds.

The reliable, Mac App Store–compliant IPC pattern proven in sandboxed macOS developer tools (including Axminster’s 2026 MCP architecture and OpenClaw’s CLI control socket) is an App Group UNIX Domain Socket. Place SV++ Studio.app and its bundled CLI relay helper (SV++ Studio.app/Contents/Helpers/svpp-ctl) into a shared com.apple.security.application-groups container and bind the socket inside ~/Library/Group Containers/<TEAMID>.svpp/s.sock. Account explicitly for macOS’s 104-byte sockaddr_un.sun_path limit, against which the user’s home directory path counts: keep the App Group suffix and socket filename ultra-short, validate path.size() < sizeof(sockaddr_un::sun_path) before binding, and fall back to loopback TCP authenticated by a 0600 per-session random bearer token inside the App Group container if a long username exceeds 104 bytes. Verify peer Process ID (PID) identity directly on the UNIX domain socket, and tie request cancellation and shutdown drainage to socket lifecycle semantics as practiced in OpenClaw’s control socket. On Linux, bind $XDG_[span_2](start_span)[span_2](end_span)[span_5](start_span)[span_5](end_span)RUNTIME_DIR/svpp-studio-<pid>.sock.

Shareable .svpp-session, .gtkw Interchange, and Python/Tcl Scripting

Store Studio workspaces as canonicalized, sorted-key .svpp-session JSON files using workspace-relative paths (stripping volatile window coordinates unless opted in, following Figma’s diffable snapshot discipline and Surfer’s .ron state files) so verification engineers can commit reproducible debug views alongside Git issues. Pair this with a pure TypeScript + C++23 bidirectional .gtkw importer/exporter supporting GTKWave @<hex_flags> (hex/dec/bin/signed/analog/highlight/rjustify), color stacks, collapsible signal groups (grp_end), aliases, expanded bit traces (trace_bit), and markers. Ship thin Python (svpp_studio) and Tcl (wvAddSignal, wvSetCursor, wvReload, svpp::run) wrappers over the IPC bus, and add VaporView-style clickable terminal and log links (rtl/alu.sv:142, top.u_axi.arvalid, @85000ps) that snap CodeMirror 6 or waveform cursor C1 on click.

2.2 Advanced Waveform, Cross-Probing, and Live Simulation Workflows

Elevating SV++ Studio’s HTML5 Canvas2D viewer into an active verification cockpit means layering protocol, power, assertion, diff, and driver semantics directly onto the shared timeline rather than fragmenting them across disconnected panels.

Sandboxed WebAssembly Protocol and Transaction Decoders (Extism / WASI)

GTKWave’s legacy filter-process model forks external binaries via execl(), which breaks command-line argument passing, forces fragile environment-variable workarounds (such as DECODE_ELF), and conflicts with macOS App Sandbox rules. Adopt Surfer’s Extism WebAssembly translator plugin architecture: run sandboxed .wasm plugins (hosted in a Web Worker inside WKWebView/WebKitGTK for zero App Sandbox friction) conforming to a compact ABI (init(signalMeta) → decode(time, raw4StateBits) → { label, color, subfields[], sourceLo[span_230](start_span)[span_230](end_span)[span_232](start_span)[span_232](end_span)cation? }). Support both single-bus value decoders (FSM enums, fixed-point, RISC-V/ARM ISA disassembly) and multi-signal protocol transaction streams (AXI4/AXI-Lite, APB, Wishbone, SPI/I2C) rendered at configurable transactions_line_height. Ship built-in first-party decoders for AXI4, APB, FSM enums, and RISC-V while allowing teams to drop project-specific .wasm translators into .svpp/translators/.

Verdi-Class "Active Driver / Load at Time T" and Inline RTL Annotation

Verdi’s core productivity advantage is distinguishing active causality at timestamp T from static fan-in/fan-out, which swamps engineers in inactive case and if-else branches. Because sv++ already elaborates the full IEEE 1800-2023 AST, netlist, and UPF 3.1 power intent in memory—delivering Verdi’s KDB semantics with zero separate KDB compile pass—expose StudioController::trace_active_driver(sig, t) and StudioController::trace_active_loads(sig, t). Double-clicking any waveform region at cursor C1 resolves the exact assignment branch, continuous assign, or UPF isolation/corruption rule active at t, highlights that line in CodeMirror 6, and expands one hop backward (drivers) or forward (loads) in the Causal Cone schematic across clock boundaries (matching Verdi’s TFV and Questa Visualizer’s TimeCone).

Synchronize CodeMirror 6 bidirectionally with the timeline: whenever cursor C1 moves, push debounced values for visible RTL identifiers into a CodeMirror 6 StateField rendering inline Decoration.widget badges (e.g., = 8'hFF, = 1'bx) mirroring Verdi nTrace Active Annotation. Add Questa Visualizer–style biometric/value search (locate every signal equal to a target vector or X inside [C1, C2]) alongside muscle-memory EDA hotkeys: N / Shift+N for next/previous edge and Ctrl+W from CodeMirror to pull selected RTL signals straight into the waveform viewer.

Native SVA Assertion Markers and UPF 3.1 Power-Domain Track Shading

Because sv++ simulates IEEE 1800 SVA and IEEE 1801 UPF 3.1 natively, SV++ Studio can surface first-class verification overlays unavailable in generic open-source viewers. Render SVA attempt starts, passes, failures, and vacuous passes as timeline glyphs on assertion tracks (with optional vertical ticks across all tracks); clicking a failed assertion expands its antecedent and consequent sub-expressions into child waveform rows (Verdi’s Expand Property Signal workflow). For UPF 3.1, paint translucent background bands behind every signal belonging to a switched power domain (ON transparent, ISOLATED soft amber, RETENTION soft blue, OFF/corrupted diagonal hatch), coupled with a UPF Domain Crossings table where clicking an illegal crossing jumps C1 directly to the violation instant.

Golden-vs-Actual Waveform Diff Overlay (SimCompare Pattern)

Comparing a passing golden FST against a failing regression FST rapidly narrows regressions to the first diverging cycle. Build a C++23 event-matching diff engine (sv++ diff golden.fst actual.fst) supporting whole-hierarchy or scoped comparisons and optional signal time-shift offsets. In Studio, overlay golden and actual traces with red mismatch spans on Canvas2D paired with a Comparison Results Sidebar sorted by earliest divergence time; clicking any mismatch snaps C1 to the divergence start and C2 to its end, enabling a single click into Active Driver tracing.

Analog/Step-Plot Tracks, Persistent Groups, Triggers, and Simulation Rewind

Add per-track analog-step and analog-linear display modes with auto-ranging Y-axes, configurable height multipliers (analog_waveform_multiplier: 4 default, matching Surfer and GTKWave), and a preserve_glitches_real toggle so consecutive equal real samples remain intact for accurate interpolation, plus Dinotrace and Zero digital trace styles. Support nested collapsible signal groups, keyboard divider insertion (d), Alt+Up/Down signal reordering, persistent watchlists, and a live Marching Mode that tracks simulation time progression. Pair conditional value-change triggers (stop when top.fsm == ERR && !rst_n) with Verdi-style Reverse Debug / Simulation Rewind: exploit sv++’s sub-millisecond simulation speed by taking periodic serialized kernel checkpoints (e.g., every 10k cycles), restoring the nearest checkpoint prior to target time T, and deterministically re-simulating forward to T so engineers can step backwards across value changes and assertion failures without restarting long runs.

2.3 UVM and AI-Native Verification UX

UVM Topology, Objection Timeline, and RAL Register View

Class-based UVM testbenches fail in ways pure RTL signals obscure—hung phases from un-dropped objections, unconnected TLM ports, or RAL mirror drift. Add three focused panels driven by lightweight C++23 kernel hooks. First, a UVM Topology and TLM Connectivity View (inspired by Sigasi’s UVM Topology View and Aldec Riviera-PRO’s data-flow visualizer) renders the live uvm_component tree (env → agent → sequencer / driver / monitor / scoreboard) and TLM port/export/FIFO bindings, explicitly flagging unconnected ports or unresolved uvm_config_db lookups. Second, an Objection and Phase Timeline plots raise_objection/drop_objection counts per component on the shared time axis so a stalled run_phase pinpoints the exact offending component and source line. Third, a UVM RAL Register Inspector displays uvm_reg_block/uvm_reg/uvm_reg_field hierarchies with address offsets, access policies (RW, RO, W1C), and side-by-side Desired vs. Mirrored vs. Actual DUT Hardware values—highlighting mirror mismatches in red and jumping straight from any read/write/peek/poke access to the bus transaction timestamp on Canvas2D.

Coverage-Hole-to-Waveform Closure

Connect SV++’s UCIS database directly to interactive waveform debugging, matching Siemens Questa Visualizer’s Coverage Debugging Mode. Present covergroups, coverpoints, crosses, and assertion coverage alongside multi-cross hole analysis reporting a "hole effect" priority score (estimating the aggregate cross-coverage gain if a shared hole is closed). Double-clicking any uncovered coverpoint, branch, or assertion jumps CodeMirror 6 to its definition and offers "Add Witness / Related Signals to Waveform" using UCIS witness metadata or AST-extracted signals referenced by the property.

Verifiable Multi-Step AI Debug Playbooks

Recent RTL debugging agent architectures—Tencent’s open-source wave-mcp (exposing 34–37 deterministic waveform and netlist tools across MCP and CLI), hdl-wave-ai, VerilogCoder, and Columbia/Google’s BTTF—show that LLMs debug hardware far more accurately when operating through typed deterministic tools rather than raw VCD text. Upgrade SV++ Studio’s Copilot pane with three architectural guardrails. First, apply cursor-bounded context injection (as in hdl-wave-ai): automatically scope agent queries to the active signal list and [C1, C2] cursor range so local Ollama models stay fast and accurate without scanning multi-gigabyte FST files. Second, expose SV++’s C++23 analysis tools (diff_waveforms, active_drivers, active_loads, trace_x, query_sva_failures, query_upf_state, query_coverage_holes) identically to the built-in Copilot and external MCP clients (Claude Code, Cursor, Codex), rendering findings with clickable [85000ps](#t=85000ps) timestamp chips that pan Canvas2D and highlight the Causal Cone without full-pane flicker. Third, enforce the "AI Drives the Check; sv++ Grades the Homework" principle: never let the LLM certify its own RTL fix. Every inline CodeMirror 6 diff card should include a one-click "Verify Patch" playbook action that applies the patch in an isolated copy, executes sv++ sub-millisecond recompile, SVA checks, and golden-vs-actual diffing, and stamps the Copilot card with a deterministic C++23 PASS / FAIL receipt before the engineer commits.

Part 3: Prioritized Phased Implementation Roadmap

Building features before testability compounds UI regressions across Dockview, Canvas2D, and AppKit, while building test infrastructure in isolation delays user value. The three-phase roadmap below sequences shared control plumbing first so every Phase 3 verification feature ships simultaneously with CLI/WCP control and automated Tier 1–3 regression coverage. Week ranges and quantitative exit gates below are proposed targets to tune to your team size and CI hardware.

Phase 1: Quick Wins and Shared Control Foundation (Weeks 1–4)

Phase 1 eliminates the highest-leverage sources of UI test flakiness while establishing the single typed protocol shared by Playwright, WCP, and the sv++ CLI:

1. Unified StudioCommandBus and WCP v0 in DriverServer (apps/svpp-studio/core/, src/commands/): Implement the no-exceptions StudioCommandRouter, wire core WCP v0 verbs (load, add_items, cursor_set, set_item_colo[span_17](start_span)[span_17](end_span)r, waveforms_loaded), and expose the debug-gated window.__SVPP_STUDIO__ inspection handle.

2. Canvas2D Display-List Split, NaN Trap, and prefers-reduced-motion Snap (src/waveform/): Refactor waveform rendering into pure buildWaveformScene() plus thin paintWaveformScene(); install createValidatingContext() in dev/test builds to trap non-finite Canvas2D arguments; add instant camera snap under prefers-reduced-motion: reduce; migrate radix, X/Z, hit-test, and cursor delta math into sub-second Vitest specs.

3. Controllable Node HTTP SSE Fixture and CodeMirror 6 Diff Unit Tests (tests/e2e/fixtures/, src/editor/): Replace any static Copilot mocks with the chunk-by-chunk HTTP SSE worker fixture, and add pure Vitest EditorState tests for inline RTL diff apply/reject/undo and transactionFilter guards.

4. Dockview reuseExistingPanels and .svpp-session / .gtkw Interchange (src/layout/, src/session/): Upgrade layout restoration to fromJSON(layout, { reuseExistingPanels: true }) and ship canonical .svpp-session JSON plus .gtkw import/export backed by round-trip Vitest fixtures.

Proposed Phase 1 Exit Gate: Zero waitForTimeout calls in test suites; actionTimeout: 5_000 enforced; ≥95% branch coverage on Canvas2D scene generation, .gtkw serialization, and CodeMirror diff transactions; 20 consecutive clean local runs with zero flakes.

Phase 2: Complex Operations Verification Harness (Weeks 5–10)

Phase 2 decomposes e2e_browser_test.mjs into an industrial-grade, sharded, cross-layer suite covering authentic pointers, visuals, fuzzing, kernel parity, and native macOS chrome:

1. Isolated Playwright Real-Pointer Suites: Split the monolithic CDP script into parallel @playwright/test specs owning ephemeral temp directories and 127.0.0.1:0 DriverServer ports. Implement dragWithHoverContract specs for Dockview tab splits, closes, edge-group collapse, and sash min/max clamping; multi-signal hierarchy→waveform DnD; Playwright 1.60 locator.drop() external file drops; portal context menu viewport clamping; ⌘K focus-trap and focus-restoration contracts; and a page.clock spec validating smooth rAF inertia termination.

2. Dockerized Cross-OS Visual Regression (1× and 2× DPR): Add a unified developer/CI command running toHaveScreenshot({ animations: 'disabled' }) inside pinned mcr.microsof[span_195](start_span)[span_195](end_span)t.com/playwright Docker containers with bundled webfonts so macOS developers and Linux CI share identical baselines.

3. Model-Based Fuzzer and Performance Regression Gate: Deploy a fast-check asyncModelRun fuzzer (supplemented by nightly Antithesis Bombadil runs) checking the continuous geometry, console, and Canvas2D NaN oracle after every action, alongside cache-off disableRenderCache stress benchmarks enforcing frame-time and heap/RSS budgets.

4. CLI ↔ Studio C++23 Differential Parity Suite: Add CTest differential targets asserting canonical FST, breakpoint, UCIS coverage, and causal-cone equivalence between sv++ CLI runs and multi-reload StudioController sessions.

5. Native macOS XCUITest and Linux WebKitGTK Smoke Gate: Add an Xcode UI test target on Apple Silicon CI exercising the signed, sandboxed .app (38px titlebar drag, NSMenu, NSOpenPanel + security-scoped bookmark persistence across relaunch, zero sandboxd denials, WKWebView ARIA landmarks), paired with a 5-test WebKitGTK WebDriver job on Linux.

Proposed Phase 2 Exit Gate: Sharded Playwright PR gate completes within ≤4 minutes; 500-step nightly fuzz run completes with zero geometry, NaN, or heap violations; macOS sandbox XCUITest passes with zero sandboxd denials; CLI↔Studio parity stays green across SV 2023, SystemC 3.0, UPF 3.1, and SVA regressions.

Phase 3: High-Impact GUI and GUI/CLI Features (Weeks 11–20)

Phase 3 delivers verification-architect force multipliers, with every feature shipping paired CLI/WCP commands and Tier 1–3 test coverage on day one:

1. Weeks 11–12 — App-Group IPC and sv++ studio CLI/Scripting: Implement the App Group UNIX domain socket (validating the <104-byte macOS sun_path limit and peer-PID identity), ship sv++ --studio, sv++ attach, and sv++ studio <subcommand> (including deterministic headless PNG/SVG export), publish thin Python/Tcl wrappers, and add clickable terminal timestamp/signal links.

2. Weeks 13–14 — Verdi-Class Active Driver/Load at Time T and Inline RTL Annotation: Expose UPF-aware trace_active_driver and trace_active_loads in StudioController, bind Canvas2D double-click to synchronized CodeMirror 6 and Causal Cone jumps, render cursor-synced CodeMirror 6 inline value decorations, and wire N/Shift+N edge stepping plus Ctrl+W editor-to-wave shortcuts.

3. Weeks 15–16 — Native SVA/UPF Waveform Overlays and SimCompare Diff: Render SVA pass/fail glyphs (with expandable property sub-expressions) and UPF power-domain background bands directly on Canvas2D; ship C++23 sv++ diff golden-vs-actual red mismatch spans with a Mismatch Sidebar snapping C1/C2.

4. Weeks 17–18 — WASM Protocol Decoders, Analog Tracks, and Simulation Rewind: Integrate Extism/WASM translator plugins (shipping built-in AXI4, APB, FSM, and RISC-V decoders), analog/step-plot tracks with height multipliers, Marching Mode, value-change triggers, and periodic C++23 kernel checkpoints enabling interactive reverse-debug rewind.

5. Weeks 19–20 — UVM Topology/RAL, Coverage-Hole-to-Wave, and Verifiable AI Playbooks: Deliver the UVM Topology/TLM connectivity view, Objection timeline, RAL Desired/Mirrored/Hardware inspector, UCIS multi-cross hole viewer with one-click witness waveform loading, and closed-loop Copilot playbooks (C1/C2-scoped context, clickable [timestamp] evidence, and deterministic sv++ PASS/FAIL patch verification receipts).

Proposed Phase 3 Exit Gate: Every new workbench capability is scriptable via sv++ studio and WCP, validated by deterministic Tier 1 DisplayList and C++23 kernel tests, verified by Tier 2 Playwright workflows, and locked by Tier 3 Docker visual baselines—delivering commercial-grade verification debug workflows at native C++23 interactive speed.




Sources used in the report
  VS Code | Playwright

  Smoke Tests and Automation | microsoft/vscode - DeepWiki

  Playwright End-to-End Architecture Blueprint - The Testing Academy

  zed/crates/gpui/examples/testing.rs at main - GitHub

  gpui-test - 在线工具

  New in Surfer 0.4.0

  Surfer 0.4.0 - Zenodo

  vaporview/README.md at main - GitHub

  Config parameters - Surfer Documentation

  VaporView - Visual Studio Marketplace

  vaporview/WCP_DOCS.md at main - GitHub

  HDL Wave AI - Visual Studio Marketplace

  Finding the Root Cause of a Wrong Value | Synopsys - YouTube

  Browser: Add resize capability · Issue #8099 - vitest - GitHub

  Sizing and layout - Dockview

  Interactivity API | Browser Mode - Vitest

  How to achieve browser resizing in run time using playwright? in a

  Testing Drag-and-Drop UI with Playwright 1.60's - Medium

  Effective Visual Regression Testing for Developers: Vitest vs

  Visual Regression Testing With Vitest - Markus Oberlehner

  Configuring Playwright - Vitest

  Configuring Playwright - Vitest

  Best Visual Regression Testing Tools: 10 Compared for 2026

  GitHub - dubzzz/fast-check: Property based testing framework for

  Bombadil: Property-based testing for web UIs | Hacker News

  Synopsys Verdi - Waveform Debug, nWave, FSDB & Tcl - EcrioniX

  Verdi Quick Reference Guide | PDF | Debugging - Scribd

  Verdi Tips & Tricks — ECE 411, Fall 2025 documentation

  Using Verdi for Design Understanding - Driver/Load Tracing in Verdi

  Verdi3 User Guide and Tutorial - Studylib

  Questa Visualizer Debug Environment - Siemens

  Visualizer Debug Environment - Siemens Digital Industries Software

  Questa Visualizer

  Questa Base verification solution

  Menu - GTKWave documentation - GitHub Pages

  Cannot use transaction filters in Windows #416 - gtkwave - GitHub

  GTKWave Filters for Debugging VCD Traces of RISC-V Software

  [Gtkwave-users] Self-made format converter and transaction filter for

  gtkwaverc - GTKWave Configuration File - Ubuntu Manpage

  Development - Surfer

  Intellij-ui-test-robot long-term support - JetBrains Platform

  App Sandbox | Apple Developer Forums

  Mac app extension calling connect on Unix socket gets EPERM

  Inter-process communication in a sandboxed Mac app

  macOS IPC - OpenClaw Docs

  App Groups Entitlement | Apple Developer Documentation

  macOS Sandbox - HackTricks

  macOS's Command-Line Sandboxing Tool: sandbox-exec | MyVar.dev

  Planet WebKitGTK

  CodeMirror Decorations — Underline Example - Medium

  Learning CodeMirror | The Trevor Harmon

  GitHub - kenforthewin/atomic-editor: CodeMirror 6 markdown editor

  CodeMirror 6: Proper way to listen for changes - Uncategorized

  Replicating Replace decoration functionality from CodeMirror 6

  Testing Editor State - v6 - discuss.CodeMirror

  Mock a Server-Sent Events Stream in Playwright | QASkills.sh

  GitHub - antithesishq/bombadil: Property-based testing for web and

  Demo | Fuzzing your GUI for property perfection with Bombadil

  How to test HTML5 canvas with jest? - Yonatan Kra

  Unit test on HTML5 canvas - UX-REPUBLIC

  canvas2D/spec/display-list-object.md at master - GitHub

  HTML Canvas 2D Context - W3C

  How to test react-konva components

  Accessibility Testing Reduced Motion for Real Product Flows

  Test Animations in Playwright: Automated UI Testing Guide | ExodeUI

  playwright-skill/core/visual-regression.md at main - GitHub

  Configuration (use) - Playwright

  Clock | Playwright

  Operating System Independent Screenshot Testing with Playwright

  Release v0.6.0 · surfer-project / surfer - GitLab

  (PDF) Surfer — An Extensible Waveform Viewer - ResearchGate

  Run a Plug-in - make all software programmable. Extend from within.

  Plug-in | Extism - make all software programmable. Extend from within.

  gtkwaverc - GTKWave documentation - GitHub Pages

  Source code for vcd.gtkw - pyvcd documentation!

  gtkwave tutorial - libre-soc

  CADENCE Sim Compare User MANUAL AND TCL COMMANDS

  Waveform Analysis with SimVision | joselcuevam/timer - DeepWiki

  Scripting in Simvision - Custom IC Design - Cadence Community

  Advanced Interactive Debug with Verdi – Reverse Debug | Synopsys

  Verdi Debug: Streamlining Verification Engineers' Workflow

  Debugging SystemVerilog | PDF | Class (Computer Programming)

  Questa vs. VCS vs. Xcelium: Which Simulator Is Best?

  App Sandbox | Apple Developer Documentation

  [docs] Mandatory com.apple.security.network.client Entitlement for

  Data Flow & Security Architecture - Summit AI Notes

  How to resolve a security-scoped bookmark in a File Provider

  Use NSOpenPanel/NSSavePanel on macOS · Issue #257 - GitHub

  macOS Sandbox — Bookmark file system paths to avoid asking for

  How to Persist File Access on macOS using Swift & Scoped URL

  Deploying Mac Apps Outside App Store: How to Remember User

  Security Scoped Bookmark in App Extension - Stack Overflow

  How to Test WKWebView (Embedded WebViews) in iOS Apps - Mobot

  Interacting with iOS web views using XCUITest - Aya Akl - Medium

  AUTOMATED HEURISTIC LINTER AND RESOLUTION ENGINE

  Claude Code Figma Design System: How to Test It (Tutorial)

  Core concepts | Dockview

  Saving state - Dockview

  Persistent unused panels (always keep alive) · Issue #718 - GitHub

  API - Dockview

  API | Dockview

  Edge groups - Dockview

  Resizing - Dockview

  Events - Dockview

  dockview download | SourceForge.net

  How to Test Keyboard Shortcuts, Focus Management, and

  Playwright Accessibility Testing: A Practical Guide - QAble

  Playwright Element Interactions: 6 Flawless UI Patterns

  Automated Accessibility Testing of Keyboard Navigation on Tab

  Complete Guide to Click, Fill, Hover, Keyboard, Mouse & File Upload

  Best Practices - Playwright

  UVM RAL Explained Simply (With a Working Example)

  UVM topology view - Sigasi

  Deep Dive into UVM Register Model - Agnisys

  Visualizing UVM Environments: Debug Features Deliver a Clearer

  Debug This! How To Simplify Coverage Analysis And Closure

  ucis applications: improving verification productivity, simulation

  Debugging Functional Coverage Models: Get the Most Out of Your

  Unified Coverage Interoperability Standard (UCIS) - Accellera

  Questa Visualizer adds coverage analysis to the platform | Siemens

  wave-mcp/README.en.md at main - GitHub

  Agentic AI Automates RTL Waveform Analysis And Debugging

  Human-Like Temporal Exploration Completes Agentic Action Space

  intellij-community/.idea/modules.xml at master · JetBrains ... - GitHub

  Open-source, license-free MCP server for RTL waveform ... - GitHub

  Wave MCP: RTL waveform debug server for AI agents

  Commands - Surfer




Sources read but not used
  Building Playwright Automation Tests in VS Code as a Business

  Getting Started with Website Test Automation Using VSCode and

  Playwright Test for VSCode - Visual Studio Marketplace

  Playwright Automation Framework Architecture - Stack Overflow

  Turn VS Code into a Playwright Testing IDE - YouTube

  Releases · surfer-project / surfer - GitLab

  (Temporarily) removing Tcl support from GTKWave 4 #358 - GitHub

  VaporView@1.4.7 - Visual Studio Code Package Security

  A VCD waveform viewer extension for Visual Studio Code #FPGA

  VaporView waveform viewer is embeddable outside VS Code

  vaporview/GETTING_STARTED.md at main · Lramseyer ... - GitHub

  Vaporview - a waveform viewer extension for VScode - YouTube

  Interaction - Playwright

  Best Cross-browser Testing and Visual Regression Testing tool for a

  UI Smoke Tests With Playwright | Lincoln Loop

  Verdi - Synopsys

  Verdi and Siloti Command Reference Manual

  Mixed Signal Verification of UPF based designs | DVCon Proceedings

  Automatically Generate, Budget and Optimize UPF with Synopsys

  Verdi - Synopsys Learning Center

  Questa Visualizer Debug Environment - PROLIM

  QuestaSim Fact Sheet - Siemens Digital Industries Software

  GTKWave 3.3 Wave Analyzer User's Guide

  GTKWave documentation - GitHub Pages

  gtkwave(1) — Arch manual pages

  vcd.gtkw — pyvcd 0.5.2.dev0 documentation

  FreshPorts -- cad/surfer: Extensible and snappy waveform viewer

  surfer-project / surfer - GitLab

  Sandbox blocks Unix domain socket IPC with credential managers

  IPCSocket and the App Sandbox - macOS - Xojo Programming Forum

  Using IPC Sockets from within a plugin dynamically loaded into a

  iOS Automated UI Testing with XCUITest - Medium

  Testing the UI of iOS apps using XCTest and XCUITest in Swift - Xray

  How to Run Automated UI Tests in iOS with XCUITest - YouTube

  Building a macOS Menu Bar App in Swift

  Mac menu-bar app in SwiftUI + NSPanel + ScreenCaptureKit - Reddit

  codemirror6-widget-testing - StackBlitz

  Revisiting our CodeMirror 6 implementation in React after the official

  Playwright Record the tests to generate the code - YouTube

  How to build a Code Editor with CodeMirror 6 and TypeScript

  Playwright MCP

  Playwright MCP: Testing with AI and Agents, Step by Step (2027)

  Playwright MCP + AI Agents: The Complete Guide

  NEW: Playwright MCP with SSE/HTTP Support Changes ... - YouTube

  Optimising HTML5 Canvas Rendering: Best Practices and Techniques

  CanvasRenderingContext2D - Web APIs - MDN Web Docs - Mozilla

  HTML Canvas Unit testing - javascript - Stack Overflow

  [AskJS] How to write unit tests with large dependency API surface?

  12.2: HTML Canvas 2D Examples - Engineering LibreTexts

  Introducing animation testing - Happo

  Browser | Playwright

  surfer/README.md at main - MatX-inc - GitHub

  surfer - Visual Studio Marketplace

  Surfer | Surfer

  API reference - wavesurfer.js

  Surfer - An Extensible and Snappy Waveform Viewer (Frans Skarman)

  GTKWave 3.3 Wave Analyzer User's Guide - IC-Unicamp

  Elaborating and Simulating

  How to implement the SimVision Expression Calculator with tcl

  SimVision Signal Comparison using SimCompare - YouTube

  CADENCE TUTORIAL - Ashkan Ashrafi

  Tutorial for Cadence SimVision Verilog Simulator Tool - s2.SMU

  Using Tcl Commands and Scripts - 2026.1 English

  Chapter 6 - Spectre Analog Simulator - UTK-EECS

  Verilog Simulation & Debugging Tools - Media IC & System Lab

  Store review - FullStacked

  When Apple test my macOS app they don't get permission to open a

  Entitlements | Apple Developer Forums

  [Bug]: Electron app cannot open any web page when sandboxed

  [Decision] Evaluate Mac App Store distribution (StoreKit IAP + JVM

  iOS Tampering and Reverse Engineering

  Scheduled-countdown - Free download and install on Windows

  Enabling Security-Scoped Bookmark and URL Access

  App-scoped bookmarks - AppleScriptObjC and Xcode - MacScripter

  Save And Open Panels In SwiftUI-Based macOS Apps

  How to make HTML elements accessible in WkWebView for XCTest?

  Visual Testing in Figma: Automated Validation & Design-to-Code

  What is automated design QA for Figma? - Uiprobe

  Code to canvas versus design to code: define the Figma round trip

  Capturing Creative Nuances in Human Figma Design Workflows

  Figma deep dive: Design together with code on the canvas - YouTube

  Excalidraw vs tldraw vs Miro SDK 2026 — PkgPulse Guides

  How Excalidraw Handles 10000 Shapes (Frontend System Design)

  Keyboard | Playwright

  Accessibility testing - Playwright

  Playwright UI Mode Tutorial: Visual Test Runner & Debugging

  Verdi advanced Training -6- UVM debugging view - YouTube

  Faster Debug of Complex Testbenches using Visualizer

  UVM Debug. A contest using class based testbench debug

  Introduction to SV-UVM RAL(Register Abstraction Layer). - YouTube

  UVM Register Model Example - ChipVerify

  UVM Debug using Visualizer Debug Environment - YouTube

  Functional Coverage - 2022.1 English - UG937

  Functional Coverage Using CoveragePkg - SynthWorks

  Code Coverage(Statement, Branch, Expression ... - FPGA Simulation

  Using AI to Debug More Quickly & Accurately - Synopsys

  wave-mcp - AI Agents on GitHub | SkillsLLM

  wave-mcp/CHANGELOG.md at main - GitHub

  rea vs wave-mcp - AI Skills Comparison | SkillsLLM

  Tencent/wave-mcp — GitHub trending stats & insights | Trendshift

  DAW MCP servers compared: what each one can reach - monody

  AI Agent and dide-mcp Reference | Nubecula

  Download apps for MCP, games for MCP: Softonic | 109

  2026 年顶级会议「LLM 辅助EDA 验证」技术调研报告 - 夏意渐可




Thoughts
