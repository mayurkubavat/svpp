# SV++ — 5-Layer EDA Workbench UI Testing Methodology

> **Scope:** Authoritative UI verification architecture for SV++ (React 18 + Dockview multi-pane workspace + HTML5 2D Canvas waveform viewer + CodeMirror 6 RTL source viewer + C++23 native `WKWebView` / `WebKitGTK` / `WebView2` / `--web` host).
> **Zero-Dependency Principle:** All Layer 2, Layer 3, and Layer 4 browser automation, hit-testing, layout geometry auditing, and PNG pixel-diffing run on standard Node.js built-ins + Chrome DevTools Protocol (CDP) with zero Playwright, Puppeteer, or ImageMagick npm dependencies.

---

## 1. Why Traditional Frontend Tests Missed Real Workbench Bugs

Unit tests running in `jsdom` (Layer 1) and legacy E2E scripts calling synthetic `element.click()` systematically miss entire classes of desktop EDA workbench failures:

| User-Reported Pre-Track-4 Bug | Why Layer 1 (`jsdom`) & Synthetic `.click()` Missed It | Which Layer & Invariant Now Catches It Immediately |
|---|---|---|
| **MenuBar dropdowns rendered behind dark Dockview pane headers** | `jsdom` has no CSS stacking-context compositor; synthetic `el.click()` dispatches events directly onto occluded DOM nodes regardless of z-index. | **Layer 2 (`assertUnoccludedMenuItems`)**: 5-point `document.elementFromPoint` on portal menu + top/mid/bottom items + `document.body` Portal & `z-index >= 9000` assertion. |
| **Stuck gray Dockview DnD dropzone boxes after pane rearrange / cancel** | Synthetic `DragEvent` tests never dragged real Dockview tabs or cancelled drags mid-flight with `Escape`. | **Layer 2 (`assertNoOrphanedDropzones`)**: Real pointer `Input.dispatchMouseEvent` tab rearrange + `Escape` cancel + MIME-gated `svTree` → `svWave` drop verifying ZERO visible `.dv-drop-target-*` / `.dv-dnd-compass` overlays remain. |
| **`svAgent` buttons overlapping on narrow pane resize (`200–280px`)** | `jsdom` returns `0×0` for every `getBoundingClientRect()`. | **Layer 2 (`assertNoButtonCollisions` + `resizeDockviewPaneToWidth`)**: Real Dockview sash drags shrinking panes to `220px`/`280px` across Light, Dark & High-Contrast themes, failing if ANY two sibling controls overlap (`overlapArea > 2px²`). |
| **`svSource` header status pills clipping/colliding** | Never measured control rects against container bounds at narrow pane widths or `1024×680`. | **Layer 2 (`findControlCollisions`)**: Asserts ZERO horizontal clipping outside `.source-bar` and top toolbar across `1024×680`, `1440×900`, `1920×1080`. |
| **Cluttered legacy inline buttons (`Cone`/`W?`/`X?`/`+` & `C`/`X`/`↑`/`↓`/`×`)** | Old tests explicitly clicked the noisy inline buttons instead of enforcing clean `svTree` and `svWave` rows. | **Layer 2 (`runExplorerSuite`)**: Strictly bans inline `<button>` elements inside `tree-sig-*` rows and bans `C`/`X`/`↑`/`↓`/`×` inside `trace-row-*` rows (only multi-bit `expand-bus-*` chevron permitted). |
| **Fractional sub-precision timestamps (`16.37`) & broken drag-zoom / markers** | Never dispatched real pointer clicks/drags on the `<canvas>` or inspected quantized cursor coordinates and rendered pixels. | **Layer 3 (`runWaveformCanvasSuite`)**: Real fractional-X canvas clicks + `isQuantizedToTimescale(t, precisionStep)` + mid-drag rubber-band box check + LTR zoom / `[` undo / RTL zoom-full + analog pixel-delta check. |

---

## 2. The 5-Layer EDA Workbench UI Testing Pyramid

```text
                         /\
                        /L5\      Native macOS SV++.app WKWebView Smoke Protocol
                       /----\     (Retina DPR=2, NSDraggingSession, trackpad inertia)
                      /  L4  \    Visual Regression Golden PNG Pixel Diffs
                     /--------\   (6 canonical states x Light / Dark / High-Contrast)
                    /    L3    \  Canvas Geometry, Timescale Quantization & Pixel Probes
                   /------------\ (DPR bitmap, color diversity, drag-zoom, analog delta)
                  /      L2      \ Real-Pointer CDP Hit-Test, Occlusion, DnD & Layout Sweep
                 /----------------\(Input.dispatchMouseEvent, elementFromPoint, sash resize)
                /        L1        \Logic, Reducers, Timescale Math & Component Contracts
               /____________________\(Vitest + jsdom + Node --test harness unit tests)
```

| Layer | Runner / Stack | Determinism | Primary Defect Classes Caught | Run Command |
|---|---|---|---|---|
| **Layer 1** | Vitest (`jsdom`) + `node --test` | 100% deterministic | Store reducers, `snapToTimescale`, marker CRUD, `.svppw` codecs, radix/analog math, RPC serialization, shortcut dispatch, harness geometry & PNG codec math | `cd apps/svpp-studio && npm test && npm run test:e2e:unit` |
| **Layer 2** | Headless Chrome CDP (`scripts/e2e_browser_test.mjs`) against live C++23 `svpp-studio --web` | Deterministic (fixed viewport + DPR=2 + live host) | Z-index occlusion, stacking contexts, orphaned DnD dropzones, narrow-pane button overlap & clipping across themes × viewports, legacy inline-button regressions, Portal context menus, live kernel RPC roundtrips, zero console/page errors | `cd apps/svpp-studio && npm run test:e2e` |
| **Layer 3** | Headless Chrome CDP Canvas & Geometry Probes (`e2e/feature_matrix.mjs`) | Deterministic | Blank/unpainted canvases, fractional sub-precision cursor drift, broken LTR/RTL drag-zoom or rubber-band overlay, zoom-stack regressions, broken analog step/linear rendering, X/Z rendering | Included in `npm run test:e2e` (`--suite waveform`) |
| **Layer 4** | Node.js PNG Comparator (`e2e/visual_regression.mjs`) | Deterministic per platform font stack (configurable tolerance) | Subtle visual regressions: broken contrast in High-Contrast/Dark, misaligned icons, badge clipping, Dockview dropzone styling, theme token regressions | `cd apps/svpp-studio && npm run test:visual` / `npm run test:visual:check` |
| **Layer 5** | Native macOS `SV++.app` (`WKWebView` + C++23 host) | Manual / Scriptable smoke | macOS-only `WKWebView` differences: native `NSDraggingSession`, `backdrop-filter`, trackpad momentum wheel, `PickNativeDesktopFile`, `mac-overlay` traffic-light clearance | See Section 7 Smoke Protocol |

---

## 3. Layer 1 — Logic, State & Harness Unit Verification

Layer 1 verifies TypeScript/JavaScript logic in milliseconds without a browser:

1. **Workbench React / Store / Waveform Unit Tests (`npm test`):**
   - `studioStore` reducers & live SSE/polling state synchronization, including default `svAgent` visibility (`paneVisibility.right === false`).
   - `themes.ts`: verifies default `archival-lab-light` (Warm Archival Light), selectable presets (`archival-lab-dark`, `graphite-mono-light`, `graphite-mono-dark`, `apple-calendar-light`, `apple-calendar-dark`, `silicon-dark`, `high-contrast`, `obsidian-eda-dark`, `slate-eda-hybrid`), and computed waveform palette tokens.
   - `timescale.ts`: `snapToTimescale(rawTime, precisionStep, minT, maxT)` exact integer-multiple snapping, unit formatting (`fs`/`ps`/`ns`/`us`/`ms`/`s`/`ticks`), and magnetic edge snapping (`<= 8px`).
   - `markers.ts`: named marker CRUD, jump-to-marker, and lossless `.svppw` layout round-trip serialization (signals, groups, radices, analog modes, heights, colors, markers).
   - `search`: forward/backward value, edge (`rising`/`falling`/`any`), and `X/Z` search.
   - `PortalMenu`, `MenuBar`, `DesignTree`, `TraceView`, `ProposalsCopilot`, `SourceView` accessibility & contract assertions.
2. **E2E Harness Self-Tests (`npm run test:e2e:unit` -> `scripts/e2e/e2e_helpers.test.mjs`):**
   - `computeHitTestPoints`: 5-point inset math + tiny-control clamping.
   - `findControlCollisions`: proves overlapping narrow-pane `svAgent` controls (`420px²`) and clipped `svSource` pills (`+28px`) fail with exact labels & rects, while valid ancestor/descendant nesting passes.
   - `isDropzoneOverlayVisible`: proves opaque/translucent overlays fail while hidden/zero-size nodes pass.
   - `isQuantizedToTimescale`: proves `16.37` fails when `precisionStep=1` while exact integer multiples pass.
   - `encodePngRgba` / `decodePng` / `comparePngBuffers` / `analyzePngColorDiversity`: lossless RFC-2083 PNG round-trip, tolerance handling, diff-PNG generation, and blank-canvas detection.

---

## 4. Layer 2 — Real-Pointer Hit-Test, Occlusion, DnD & Responsive Layout

Implemented in `apps/svpp-studio/scripts/e2e/{cdp_client,layout_audit,feature_matrix}.mjs`.

### 4.1 Real-Pointer Mandate (No Synthetic `.click()`)
Every interactive test MUST drive the browser through CDP `Input.dispatchMouseEvent` and `Input.dispatchKeyEvent`:
- `realClick(target, { button, clickCount, shift, ctrl, verifyUnoccluded })`: dispatches `mouseMoved` → `mousePressed` → `mouseReleased` at the resolved viewport coordinates.
- `realRightClick(target)`: dispatches right-button `mousePressed`/`mouseReleased` so genuine browser hit-testing opens Portal context menus.
- `realDrag(from, to, { steps, onMidDrag, cancelWithEscape })`: interpolates pointer coordinates with `buttons: 1`, runs optional mid-drag DOM/geometry probes (rubber-band box / dropzone inspection), and optionally cancels via real `Escape`.
- `realWheel(target, { deltaY })` & `realKey(key, modifiers)`: genuine wheel & keyboard dispatch.

### 4.2 Overlay Occlusion Invariant (`assertUnoccluded` / `assertUnoccludedMenuItems`)
For every MenuBar dropdown (`File`, `Demos`, `View`, `Evidence`, `Help`), right-click context menu (`explorer-signal-context-menu`, `trace-context-menu`), popover (`wave-markers-panel`, `wave-delta-popover`), and modal (`CommandPalette`, `ShortcutSheet`):
1. Bounding box must be visible (`w >= 4`, `h >= 4`, `opacity > 0.05`, `visibility !== "hidden"`) and fully within the viewport (`left >= -1`, `top >= -1`, `right <= vw + 1`, `bottom <= vh + 1`).
2. `document.elementFromPoint(x, y)` is probed at **5 points**: `center` plus the **4 inset corners** (`inset = min(4px, w/4, h/4)`).
3. For menus, the **first, middle, and last** visible `[role="menuitem"]` elements are additionally probed at their centers — catching partial occlusion where only the lower half of a dropdown slips behind a Dockview header.
4. Every probed point MUST resolve to the target element or a descendant. On failure, the harness reports the exact occluding element's tag, class, `data-testid`, computed `z-index`, and bounding rect.
5. MenuBar dropdowns must render inside a `document.body` Portal (`data-portal-menu="true"`) with `z-index >= 9000`.

### 4.3 DnD Lifecycle & Cleanup Invariant (`assertNoOrphanedDropzones`)
After EVERY drag operation (Dockview tab rearrange, Dockview tab drag cancelled with `Escape`, `svTree` → `svWave` drop, `svTree` drag cancelled with `Escape`, `svWave` vertical trace reorder) AND after every viewport resize:
- Zero elements matching `.dv-drop-target-dropzone`, `.dv-drop-target-selection`, `.dv-drop-target-anchor`, `.dv-dnd-compass`, or `[data-testid="trace-drop-indicator"]` may remain visible (`w > 1 && h > 1 && display !== "none" && visibility !== "hidden" && opacity > 0.01`).
- Waveform drop handlers strictly gate on SV++ MIME types (`application/x-svpp-signal`, `application/x-svpp-signals`, `application/x-svpp-wave-trace`, `application/x-svpp-reorder`) and NEVER call `preventDefault()` on Dockview tab drags.

### 4.4 Responsive Pane-Resize & Viewport Collision Sweep (`runThemeAndViewportSweep`)
Every visible container is audited by `assertNoButtonCollisions`:
- Enumerates all visible interactive controls (`button`, `input:not([type="hidden"])`, `select`, `textarea`, `[role="button"]`, `[role="tab"]`).
- Fails with exact control labels and rects if ANY two non-ancestor/non-descendant controls overlap by more than `2.0px²`, OR if any control clips horizontally beyond its container (`clipTolerancePx = 2.5px`, exempting explicit horizontal scroll regions).
- Sweeps the default **Warm Archival Light (`archival-lab-light`)**, **Graphite Mono Light (`graphite-mono-light`)**, **Dark**, and **High-Contrast (`high-contrast`)** presets across:
  - **3 viewports:** `1024×680` (compact laptop), `1440×900` (standard desktop), `1920×1080` (wide monitor).
  - **Narrow Dockview sash resizes** at `1440×900`: real pointer drags on `.dv-sash` shrinking:
    - **`svAgent` (`proposals-copilot` / `.copilot-pane`, when explicitly toggled on):** `220px` and `280px` (auditing `.copilot-header` and `.composer-toolbar`).
    - **`svSource` (`source-view`):** `240px` and `280px` (auditing `.source-bar`).
    - **`svTree` (`design-tree`):** `220px` and `260px` (auditing `.pane-bar`).

### 4.5 Clean EDA Row Invariant
- **`svTree` (`design-signals-table`):** Every `tree-sig-*` row MUST contain **ZERO** inline `<button>` elements (no `+`, `Cone`, `X?`, `W?`). All actions live in the Portal right-click context menu (`explorer-signal-context-menu`) and keyboard shortcuts.
- **`svWave` (`trace-view`):** Every `trace-row-*` row MUST contain **ZERO** legacy `.trace-row-btns` (`C`, `X`, `↑`, `↓`, `×`); only the multi-bit bus expand chevron (`expand-bus-*`) is permitted inline.

---

## 5. Layer 3 — Canvas Geometry, SV Timescale Quantization & Pixel Verification

Implemented in `runWaveformCanvasSuite` (`apps/svpp-studio/scripts/e2e/feature_matrix.mjs`):

1. **Bitmap & Non-Blank Color Diversity:** Verifies `[data-testid="wave-canvas"]` has positive DPR-scaled `width × height` and samples `getImageData` (with PNG fallback) asserting `distinctColors >= 4` (background, ruler/grid, trace waveforms, cursor/X-Z hatching).
2. **Strict Discrete SV Timescale Quantization:**
   - Reads `data-precision-step` from `wave-canvas` / `trace-view` (default `1`).
   - Clicks 3 fractional horizontal ratios (`23.7%`, `41.3%`, `68.9%`) across the canvas plot area.
   - Asserts every resulting `C1` timestamp satisfies `isQuantizedToTimescale(c1, precisionStep)` — strictly integer multiples of the simulation precision step, catching any floating-point `xToTime` leak (`16.37`).
   - Dispatches `Shift+Click` at `78.4%` and asserts quantized `C2` + live `Δt` readout.
3. **Drag-Zoom, Rubber-Band & Zoom Stack:**
   - Left-to-right real drag (`22% → 62%`): probes mid-drag via `onMidDrag` asserting `[data-testid="wave-zoom-box"]` / `.wave-rubberband` is rendered with `width > 6, height > 10`; on release asserts visible span narrowed (`spanAfter < spanBefore * 0.85`) and both `t_start`/`t_end` are strictly quantized.
   - Zoom Back (`wave-zoom-back` / `[`) restores prior window.
   - Right-to-left real drag (`72% → 22%`) zooms full `[0, end_time]`.
   - Cursor-anchored wheel zoom (`realWheel`) and `F` fit-all shortcut verified cleanly.
4. **Named Markers, Search, Analog Pixel Delta & Delta-Cycle Popover:**
   - Drops marker (`wave-add-marker` / `M`), verifies unoccluded `[data-testid="wave-marker-flag"]` with quantized `data-marker-time`, clicks flag to jump `C1`, inspects `[data-testid="wave-markers-panel"]`, verifies `.svppw` layout reload preserves markers, and deletes marker.
   - Exercises `[data-testid="wave-search-bar"]` (edge / value / X-Z jump to quantized timestamp).
   - Captures canvas `toDataURL` in Digital mode, switches to Analog mode via unoccluded Portal `[data-testid="trace-context-menu"]` (`ctx-mode-analog`), and asserts canvas pixel output actually changed (`canvasDigitalHash !== canvasAnalogHash`).
   - Toggles `[data-testid="wave-snap-edge-toggle"]` (`aria-pressed`) and opens unoccluded `[data-testid="wave-delta-popover"]` via `[data-testid="wave-delta-btn"]`.

---

## 6. Layer 4 — Visual Regression Golden Diffs

Implemented in `apps/svpp-studio/scripts/e2e/visual_regression.mjs`:

### 6.1 Canonical 6-State Capture Matrix (`1440×900 @ DPR=2`)
| Capture ID | Theme Preset | State Verified |
|---|---|---|
| `light_default.png` | `archival-lab-light` *(default)* | Default Debug layout with `svTree`, `svWave`, `svSource`, and `svCone` (`svAgent` off by default) |
| `light_narrow_copilot.png` | `archival-lab-light` / `graphite-mono-light` | `svAgent` toggled on and sash narrowed to `~240px` proving zero header/composer overlaps |
| `dark_default.png` | `archival-lab-dark` / `graphite-mono-dark` | Full Dark preset contrast & Dockview surface hierarchy |
| `dark_menu_open.png` | `archival-lab-dark` / `graphite-mono-dark` | `View` Portal dropdown open directly over dark Dockview pane headers (occlusion proof) |
| `dark_zoomed_wave_markers.png` | `archival-lab-dark` / `graphite-mono-dark` | Zoomed `svWave` with `C1`/`C2` cursors, `Δt` readout, and named marker flag |
| `hicon_default.png` | `high-contrast` | High-Contrast Light theme legibility, borders, and annotation badge contrast |

### 6.2 Standard-Library Node.js Pixel Comparator
- Uses RFC-2083 PNG decoding (`zlib.inflateSync`, supporting 8-bit RGB/RGBA and all 5 scanline filters: None, Sub, Up, Average, Paeth) and PNG encoding (`zlib.deflateSync` + CRC32).
- Compares every RGBA channel against golden PNGs with configurable `channelTolerance` (default `3`) and `maxDiffRatio` (default `0.8%`).
- On failure, automatically writes `<id>.diff.png` highlighting mismatched pixels in crimson (`#ff1860`) over a dimmed grayscale reference, plus `visual_manifest.json` containing SHA-256 digests and diff metrics.

---

## 7. Layer 5 — Native macOS `SV++.app` WKWebView Smoke Protocol

Chromium CDP cannot fully replicate Apple `WKWebView` / AppKit compositor quirks. Before tagging a macOS desktop release, execute this 8-step native smoke protocol against the built `SV++.app` (driving loopback `/ui/state` & `/rpc/*` in direct mode or `svppRpc` in MAS sandbox mode):

1. **Launch & Traffic-Light Clearance (`mac-overlay`):** Launch `SV++.app`; confirm Warm Archival Light loads by default with `svAgent` off, and macOS traffic-light window controls do not collide with the `SV++` brand logo or `File` MenuBar trigger at default and minimum window sizes.
2. **Retina DPR=2 Canvas Crispness:** Confirm waveform `<canvas>` backing store scales cleanly (`window.devicePixelRatio === 2`) with crisp 1px ruler ticks, zero blurry text, and no HiDPI coordinate drift on click/drag-zoom.
3. **`WKWebView` Stacking & `backdrop-filter`:** Open all 5 MenuBar dropdowns (`File`, `Demos`, `View`, `Evidence`, `Help`) and both `svTree`/`svWave` right-click context menus in Light & Dark modes; confirm zero compositing flicker or pane bleed-through.
4. **Native macOS `NSDraggingSession` DnD:** Drag a Dockview pane tab to a new split, drag another tab and press `Escape` to cancel, and drag a signal from `svTree` onto `svWave` — confirm zero stuck dropzones and clean trace insertion.
5. **Trackpad Wheel Inertia & Pinch Zoom:** Scroll horizontally/vertically and pinch-zoom on the waveform canvas with a macOS trackpad; confirm smooth cursor-anchored zoom with no runaway inertia overshoot or page bounce.
6. **Native File Dialog (`PickNativeDesktopFile`):** Press `⌘O` / click Open File; verify native `NSOpenPanel` opens cleanly and loads a `.sv` / `.vcd` / `.fst` file without blocking the host event loop.
7. **`.svppw` Save/Load & Clipboard:** Press `⌘S` to export `.svppw`, reload it via toolbar Load, and test `Copy Hierarchical Path` in `svTree` context menu (`pbpaste` matches exact hierarchical signal path).
8. **Window Resize Stress:** Rapidly drag the macOS window corner down to `1024×680` and drag `svAgent` sash to `220px`; confirm zero overlapping controls and zero `WKWebView` WebProcess crashes.

---

## 8. 100% Feature-to-Test Coverage Matrix (52 Mapped Features)

Every UI feature maps 1:1 to `FEATURE_COVERAGE_MATRIX` in `apps/svpp-studio/scripts/e2e/feature_matrix.mjs`:

| ID | Suite | Layer | Verified Feature & Invariant |
|---|---|---|---|
| `F-01` | `menubar` | L2 | MenuBar: `File` dropdown Portal & 5-point unoccluded hit-test |
| `F-02` | `menubar` | L2 | MenuBar: `Demos` dropdown Portal & 5-point unoccluded hit-test |
| `F-03` | `menubar` | L2 | MenuBar: `View` dropdown Portal & 5-point unoccluded hit-test (Light & Dark) |
| `F-04` | `menubar` | L2 | MenuBar: `Evidence` dropdown Portal & 5-point unoccluded hit-test |
| `F-05` | `menubar` | L2 | MenuBar: `Help` dropdown Portal & 5-point unoccluded hit-test |
| `F-06` | `menubar` | L2 | MenuBar: Real click menu actions (Demo switch, Theme, Evidence, Shortcuts) |
| `F-07` | `menubar` | L2 | MenuBar: `Escape` dismiss & viewport-edge clamping |
| `F-08` | `explorer` | L2 | `svTree`: Collapsible Design Hierarchy Tree (`design-hierarchy-tree`) |
| `F-09` | `explorer` | L2 | `svTree`: Scope expand/collapse & selection populates Signals Table |
| `F-10` | `explorer` | L2 | `svTree`: Clean Signals Table (`design-signals-table`) with Name/Width/Value |
| `F-11` | `explorer` | L2 | `svTree`: Instant signal filter search box (`explorer-signal-filter`) |
| `F-12` | `explorer` | L2 | `svTree`: STRICT ban on legacy inline `Cone`/`W?`/`X?`/`+` row buttons |
| `F-13` | `explorer` | L2 | `svWave`: STRICT ban on legacy inline `C`/`X`/`↑`/`↓`/`×` trace row buttons |
| `F-14` | `explorer` | L2 | `svTree`: Portal right-click context menu unoccluded hit-test |
| `F-15` | `explorer` | L2 | `svTree`: Context menu actions (`Trace Driver Cone`, `Find X-Origin`, `Add to Waveform`) |
| `F-16` | `dnd` | L2 | Dockview: Real tab drag-rearrange leaves ZERO orphaned dropzones |
| `F-17` | `dnd` | L2 | Dockview: Real tab drag cancelled via `Escape` leaves ZERO orphaned dropzones |
| `F-18` | `dnd` | L2 | DnD: `svTree` signal → `svWave` drop restores trace cleanly |
| `F-19` | `dnd` | L2 | DnD: `svTree` drag cancelled via `Escape` leaves ZERO orphaned dropzones |
| `F-20` | `dnd` | L2 | DnD: `svWave` vertical trace reorder leaves ZERO orphaned dropzones |
| `F-21` | `waveform` | L3 | Canvas: Non-zero DPR-scaled bitmap & non-blank multi-color waveform render |
| `F-22` | `waveform` | L3 | Timescale: Single-click `C1` strictly quantized to SV precision step |
| `F-23` | `waveform` | L3 | Timescale: `Shift+Click` `C2` strictly quantized with live `Δt` readout |
| `F-24` | `waveform` | L3 | `svWave`: Left-to-right real drag displays rubber-band box (`wave-zoom-box`) |
| `F-25` | `waveform` | L3 | `svWave`: Left-to-right drag zooms into quantized `[t0, t1]` window |
| `F-26` | `waveform` | L2 | `svWave`: Zoom Back (`[` / `wave-zoom-back`) restores prior window from stack |
| `F-27` | `waveform` | L2 | `svWave`: Right-to-left real drag zooms full `[0, end_time]` |
| `F-28` | `waveform` | L2 | `svWave`: Scroll wheel cursor-anchored zoom & `F` fit-all shortcut |
| `F-29` | `waveform` | L2 | Markers: Drop named marker (`M` / `wave-add-marker`) & unoccluded ruler flag |
| `F-30` | `waveform` | L2 | Markers: Click marker flag / panel jumps `C1` directly to marker timestamp |
| `F-31` | `waveform` | L2 | Markers: Markers panel CRUD & `.svppw` layout save/load roundtrip |
| `F-32` | `waveform` | L2 | Search: Value / Edge / X-Z search bar jumps `C1` to quantized transition |
| `F-33` | `waveform` | L2 | Trace Context Menu: Portal unoccluded Radix switch (`Hex→Dec→Hex`, no double prefix) |
| `F-34` | `waveform` | L3 | Analog Mode: Toggle Analog via context menu changes rendered canvas pixels |
| `F-35` | `waveform` | L2 | `svWave`: Snap-to-Edge toggle & Delta-Cycle popover unoccluded inspection |
| `F-36` | `layout` | L2 | Layout: Light themes @ `1024×680`, `1440×900`, `1920×1080` zero collisions/clips |
| `F-37` | `layout` | L2 | Layout: Dark themes @ `1024×680`, `1440×900`, `1920×1080` zero collisions/clips |
| `F-38` | `layout` | L2 | Layout: High-Contrast theme @ `1024×680`, `1440×900`, `1920×1080` zero collisions/clips |
| `F-39` | `layout` | L2 | Narrow Pane: `svAgent` resized to `220px`/`280px` zero header & composer overlaps |
| `F-40` | `layout` | L2 | Narrow Pane: `svSource` resized to `240px`/`280px` zero bar pill overlaps/clips |
| `F-41` | `layout` | L2 | Narrow Pane: `svTree` resized to `220px`/`260px` zero bar overlaps/clips |
| `F-42` | `workbench` | L2 | Sim Transport: Reset, Step Δ, Step Time, Run +50t, Run to End live kernel clock |
| `F-43` | `workbench` | L2 | Toolbar: Zoom In/Out/Fit, Theme cycle toggle, Command Palette, Shortcut Sheet |
| `F-44` | `workbench` | L2 | Demo Switcher: X-Origin Pipe, Sync Counter, Tri-State Bus clean reload |
| `F-45` | `workbench` | L2 | Panel: `svCov` (Coverage & UCIS) render + zero button collisions |
| `F-46` | `workbench` | L2 | Panel: `svPower` (UPF 3.1 Power) render + zero button collisions |
| `F-47` | `workbench` | L2 | Panel: `svAssert` (SVA Assertions) render + zero button collisions |
| `F-48` | `workbench` | L2 | Panel: `svDiag` (Compiler Diagnostics) render + zero button collisions |
| `F-49` | `workbench` | L2 | Breakpoints: Add/Toggle/Delete `@25` verified via live C++23 `/rpc/breakpoints` |
| `F-50` | `workbench` | L2 | Force/Release: Live force `8'hAA` & release verified via `/rpc/get_workspace_summary` |
| `F-51` | `visual` | L4 | Visual Regression: 6 canonical PNGs (Light/Dark/High-Contrast, Menu, Narrow `svAgent`, Wave) |
| `F-52` | `workbench` | L2 | Runtime Hygiene: ZERO `console.error` & ZERO uncaught page exceptions |

---

## 9. Canonical `data-testid` & DOM Contract Reference

- **MenuBar & Portals:** `unified-top-toolbar`, `menu-trigger-{File,Demos,View,Evidence,Help}`, `menu-dropdown-{File,Demos,View,Evidence,Help}` (`role="menu"`, `data-portal-menu="true"`).
- **`svTree`:** `design-tree`, `design-hierarchy-tree`, `tree-scope-<fullPath>`, `design-signals-table`, `explorer-signal-filter`, `tree-sig-<path>`, `explorer-signal-context-menu` (`ctx-explorer-{add-wave,cone,xorigin,why,force,source,copy}`).
- **`svWave` & Canvas:** `trace-view`, `wave-canvas` (exposing `data-t-start`, `data-t-end`, `data-c1`, `data-c2`, `data-precision-step`, `data-time-unit`, `data-timescale-str`), `wave-zoom-box`, `wave-toolbar`, `wave-zoom-{back,fwd,fit}`, `wave-snap-edge-toggle`, `wave-add-marker`, `wave-markers-toggle`, `wave-markers-panel`, `wave-marker-flag` (`data-marker-id`, `data-marker-time`), `wave-delta-btn`, `wave-delta-popover`, `wave-search-bar` (`wave-search-{mode,input,prev,next,status}`), `trace-row-<path>`, `trace-context-menu` (`ctx-radix-*`, `ctx-mode-{digital,analog,analog-linear}`, `ctx-action-*`).
- **Panes & Controls:** `dockview-workspace`, `proposals-copilot`, `source-view`, `evidence-console`, `coverage-panel`, `power-panel`, `assertions-panel`, `diagnostics-panel`, `breakpoints-panel`, `theme-switcher`, `tb-demo-select`, `tb-sim-*`, `cursor-{c1,c2,dt}-pill`.

---

## 10. Running & Debugging the Suite

```bash
# 1. Layer 1: Vitest + E2E harness unit tests
cd apps/svpp-studio
npm test
npm run test:e2e:unit

# 2. Build fresh workbench bundle before Layer 2/3/4 runs
npm run build

# 3. Layer 2 + Layer 3 full CDP suite (auto-discovers newest svpp-studio binary)
npm run test:e2e

# 4. Run against an explicit release binary + capture Layer 4 canonical screenshots
node scripts/e2e_browser_test.mjs \
  --bin ../../out/build/release/apps/svpp-studio/host/svpp-studio \
  --suite all \
  --out-dir ../../out/visual-e2e \
  --json-report ../../out/e2e-report.json

# 5. Run targeted suites or collect all failures in one pass (diagnostic audit)
node scripts/e2e_browser_test.mjs --suite menubar,layout --continue-on-failure

# 6. Layer 4 golden visual regression update & check
npm run test:visual:update
npm run test:visual:check
```
