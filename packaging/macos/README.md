# macOS Distribution, Signing & App Store Connect Submission Kit (`com.mayurkubavat.svpp`)

Zero secrets are stored in this repository. All signing certificates and private keys live in your macOS Keychain (locally) or GitHub Actions Encrypted Secrets (in CI).

---

## 1. App Store Connect Submission Kit (Copy-Paste Ready)

### Core App Metadata

| Field | Value | Limit / Notes |
| --- | --- | --- |
| **App Name** | `SV++` | <= 30 chars (4 chars) |
| **Subtitle** | `SystemVerilog & UVM Simulator` | <= 30 chars (29 chars) |
| **Bundle ID** | `com.mayurkubavat.svpp` | Matches `Info.plist.in` & provisioning profile |
| **Apple ID** | `6840538592` | App Store Connect numeric app ID |
| **Team ID** | `D5QC3DXKLB` | Apple Developer Team ID |
| **SKU** | `com.mayurkubavat.svpp` | Internal unique SKU |
| **Primary Category** | `Developer Tools` | `public.app-category.developer-tools` |
| **Secondary Category** | `Productivity` | Optional secondary category |
| **Age Rating** | `4+` | None across all content descriptors; no unrestricted web access or UGC |
| **Export Compliance** | `No` (`ITSAppUsesNonExemptEncryption = false`) | Uses no non-exempt encryption |
| **Privacy Nutrition Label** | `Data Not Collected` | Zero data collected across all Apple categories |
| **Support URL** | `https://github.com/mayurkubavat/svpp/issues` | Public support & bug tracker |
| **Privacy Policy URL** | `https://github.com/mayurkubavat/svpp/blob/main/PRIVACY.md` | Root `PRIVACY.md` |
| **Copyright** | `© 2026 Mayur Kubavat` | Matches `NSHumanReadableCopyright` |

### Promotional Text (`<= 170` chars — 163 chars)

```text
Pure C++23 IEEE 1800-2023 SystemVerilog & UVM 1.2 simulator with VCS/Verdi-grade waveforms, SimVision hierarchy, causal X-origin cones, and 100% offline execution.
```

### Keywords (`<= 100` chars, comma-separated, zero wasted spaces — 96 chars)

```text
SystemVerilog,Verilog,UVM,FPGA,ASIC,RTL,waveform,VCD,FST,EDA,simulator,SVA,hardware,verification
```

### Full App Description

```text
SV++ is a native macOS IEEE 1800-2023 SystemVerilog, UVM 1.2, SVA, and UPF 3.1 verification workbench powered by a pure C++23 clean-room simulation engine — running 100% locally on Apple Silicon with zero cloud dependencies, zero license servers, and zero telemetry.

ENGINEERED FOR SILICON DESIGN & VERIFICATION
• Pure C++23 IEEE 1800-2023 Simulator: Full 4-state (0/1/X/Z) stratified event scheduler, clocking blocks, interfaces/modports, classes, constrained-random verification (CRV), functional & RTL code coverage (Line/Branch/Toggle/FSM + unified UCIS XML export), SystemVerilog Assertions (SVA), and IEEE 1801 UPF 3.1 low-power visualization.
• Built-In UVM 1.2 + RAL Library: Bundled pure-SystemVerilog UVM 1.2 package (`uvm_pkg.sv`, `uvm_macros.svh`, `uvm_seq.svh`, `uvm_reg.svh`) ready out of the box inside the sandboxed app bundle.
• Instant Offline RTL Demos: Launch straight into runnable built-in demos (X-Origin Pipeline Bug, 4-bit Sync Counter, Tri-State Bus Contention) or open your own `.sv`, `.svh`, `.v`, `.vcd`, `.fst`, and `.svppw` files and multi-file RTL project folders.

VCS / VERDI-GRADE WAVEFORM VIEWER
• Interactive 4-State & Analog Traces: Crisp Retina rendering with Digital, Analog Step, and Analog Linear display modes, expandable multi-bit buses, 6 radices (Hex, Bin, Unsigned, Signed, Octal, ASCII), custom row heights, color swatches, and trace groups.
• Precision Cursors & SV Timescale Snapping: Strict integer SystemVerilog timescale quantization with magnetic 8px transition edge snapping, primary/secondary cursors (C1 / C2), live Δt and frequency readout, and zero-time delta-cycle inspection.
• Familiar EDA Gestures & Named Markers: Left-to-right rubber-band drag zoom with `[` / `]` zoom history stack, right-to-left drag zoom-full, named color-coded ruler markers (`M`), value/edge/X-Z search (`Tab` / `Shift+Tab`), and `.svppw` layout save/restore.

SIMVISION-STYLE HIERARCHY & CAUSAL ROOT-CAUSE DEBUG
• Split Design Explorer: Collapsible nested module hierarchy tree paired with a clean 3-column Signals table (Name, Kind/Width, Live Value @ C1), instant filtering, multi-select drag-and-drop to waveform, and context-menu root-cause actions.
• Causal Driver Cone & X-Origin Schematics: Interactive ELK.js backward causality graphs trace unknown (`X`) propagation and driving RTL branches directly back to exact `file:line` source locations.
• Live Interactive Debug: Simulation transport controls (Reset, Step Δ, Step Time, Run +50t, Run to End), breakpoints, live signal Force/Deposit/Release, and dedicated Coverage & UCIS, UPF 3.1 Power, SVA Assertions, and Compiler Diagnostics panels.

PRIVACY-FIRST & NATIVE MACOS DESIGN
• Swappable Themes: Apple Calendar Light, Apple Calendar Dark, Silicon Dark, and High Contrast Light.
• Optional Local AI Copilot: Optionally connect to your own local Ollama instance on `127.0.0.1:11434` for offline RTL debug assistance — never required, zero remote servers.
• 100% Private: Data Not Collected. No accounts, no tracking, no analytics, and strict macOS App Sandbox file access.
```

### App Privacy ("Nutrition Label")

Select **"No, we do not collect data from this app"** in App Store Connect (`Data Not Collected`). See root [`PRIVACY.md`](../../PRIVACY.md) for the full policy text published at:
`https://github.com/mayurkubavat/svpp/blob/main/PRIVACY.md`

### EU Digital Services Act (DSA) Trader Status Notes

When distributing in the European Union App Store, App Store Connect requires declaring trader status under EU DSA Articles 30–31:
- **If distributed free / non-commercial by an individual developer:** You may declare **"This is not a trader account"** (non-trader status; personal contact address/phone is not publicly displayed on the EU storefront).
- **If distributed as a paid app or under a commercial entity:** Declare **"This is a trader account"** and verify the required public contact email, phone number, and business address in App Store Connect → Business → Compliance before submitting for EU regions.

### App Review Notes (Copy-Paste Ready)

```text
SV++ is a 100% offline, on-device IEEE 1800-2023 SystemVerilog & UVM 1.2 simulator and waveform workbench. Zero account, login, license key, or internet connection is required.

QUICK VERIFICATION STEPS (OFFLINE, < 2 MINUTES):
1. Launch SV++. The built-in "X-Origin Pipeline Bug" RTL demo (`demo/x_origin_pipe.sv`) compiles and simulates automatically on startup — displaying the Design Hierarchy + Signals explorer, RTL Source, interactive 4-state Waveform, and Causal Schematic.
2. Switch built-in offline demos via the "Demos" menu ("4-bit Sync Counter", "Tri-State Bus Contention", or back to "X-Origin Pipeline Bug").
3. Test VCS/Verdi waveform controls:
   - Click on the waveform canvas to place C1; Shift+Click to place C2 and view live Δt + frequency.
   - Drag left-to-right on the waveform canvas to zoom in; press `[` to zoom back; drag right-to-left (or press `F`) to fit full trace.
   - Press `M` (or click "+ Marker") to place a named marker flag on the time ruler.
   - Right-click any trace row or explorer signal to open the context menu (Trace Driver Cone, Find X-Origin, Radix, Analog Mode).
4. Test inspection panels via the "View" menu: Coverage & UCIS, Breakpoints & Forces, UPF 3.1 Power, SVA Assertions, and Theme switcher (Light / Dark / High Contrast).
5. Test sandboxed file/folder access (optional): Use File -> Open File... (Cmd+O) to open any `.sv`, `.v`, `.vcd`, `.fst`, or `.svppw` file, or File -> Open Folder... (Shift+Cmd+O) to open a multi-file RTL / UVM / ALU / FIFO / UPF directory (the bundled UVM 1.2 library is loaded directly from `SV++.app/Contents/share/uvm`). Use File -> Save Layout... (Cmd+S) to export a `.svppw` file via the native macOS Save Panel.

APP SANDBOX ENTITLEMENT JUSTIFICATION:
• `com.apple.security.files.user-selected.read-write`: Strictly for user-selected RTL source files/folders (`NSOpenPanel` with security-scoped resources) and exporting waveform layouts (`.svppw`) or coverage reports (`.xml`) via `NSSavePanel`.
• `com.apple.security.network.server`: The native C++23 host runs an internal HTTP/SSE bridge bound STRICTLY to localhost `127.0.0.1` (default port 7474 with automatic ephemeral loopback port fallback; NEVER `0.0.0.0`) so the embedded `WKWebView` workbench communicates with the local simulation engine.
• `com.apple.security.network.client`: Used solely by the embedded `WKWebView` to reach the internal `127.0.0.1` simulation bridge and, if explicitly used by the user, an optional user-installed local Ollama server at `127.0.0.1:11434`. Zero external/remote connections are made, and SV++ works 100% offline with zero error popups when Ollama is not running.
```

---

## 2. Packaging & Verification Files

| File | Purpose |
| --- | --- |
| `PRIVACY.md` | Apple-review-ready "Data Not Collected" privacy policy |
| `packaging/macos/Info.plist.in` | Bundle metadata (`com.mayurkubavat.svpp`, `Developer Tools`, `ITSAppUsesNonExemptEncryption = false`, ATS local networking, `.sv`/`.svh`/`.v`/`.vh`/`.vcd`/`.fst`/`.svppw` document types) |
| `packaging/macos/entitlements-mas.plist` | Minimal App Store-safe App Sandbox entitlements (`app-sandbox`, `files.user-selected.read-write`, `network.server`, `network.client`; zero `disable-library-validation` or JIT exceptions) |
| `packaging/macos/entitlements-direct.plist` | Hardened Runtime entitlements for Direct Notarized `.dmg` builds (`disable-library-validation` for CLI user DPI-C/VPI `.dylib` loading) |
| `scripts/package_macos_release.sh` | Builds fresh Studio UI + C++23 binaries (`-DSVPP_MAS_SANDBOX=ON` for MAS), bundles `Contents/share/uvm/*`, recursively vendors & rewrites non-system `.dylib`s, strips external `LC_RPATH`s, signs, packs `.pkg`/`.dmg`, and invokes `verify_macos_bundle.sh` |
| `scripts/verify_macos_bundle.sh` | Standalone bundle purity & signature gate (`codesign --verify --deep --strict`, `pkgutil --check-signature`, `otool -L` + `LC_RPATH` leak check, `Contents/share/uvm` completeness, `Info.plist` & entitlements validation) |
| `apps/svpp-studio/scripts/capture_mas_screenshots.mjs` | Zero-dependency Node + CDP generator producing 4 Retina `2880×1800` (16:10) App Store Connect screenshots |
| `.github/workflows/macos-release.yml` | Ephemeral-Keychain CI workflow for tagged or manual MAS `.pkg` & Direct `.dmg` builds |

---

## 3. Local Build, Verification & Release Commands

### 1. Mac App Store (`.pkg`) — Build & Verify Locally
```bash
./scripts/package_macos_release.sh --mode mas --version 1.5.0 --build 1

# Run standalone verification gate explicitly (also executed automatically by package_macos_release.sh)
./scripts/verify_macos_bundle.sh \
  --mode mas \
  --app out/dist/macos/mas/SV++.app \
  --pkg out/dist/macos/mas/SV++-1.5.0-mas.pkg
```

Upload only when ready for App Store Connect via Apple Transporter app or:
```bash
xcrun altool --upload-package out/dist/macos/mas/SV++-1.5.0-mas.pkg \
  --type macos --apple-id 6840538592 --bundle-id com.mayurkubavat.svpp \
  --bundle-version 1 --bundle-short-version-string 1.5.0 \
  --apiKey <KEY_ID> --apiIssuer <ISSUER_ID>
```

### 2. Direct Notarized (`.dmg` with full CLI + DPI-C/VPI)
Build and verify locally (without notarizing):
```bash
./scripts/package_macos_release.sh --mode direct --version 1.5.0 --build 1

./scripts/verify_macos_bundle.sh \
  --mode direct \
  --app out/dist/macos/direct/SV++.app \
  --dmg out/dist/macos/direct/SV++-1.5.0-arm64.dmg
```

Store notarization credentials once in your macOS Keychain, then build, sign, notarize, and staple:
```bash
xcrun notarytool store-credentials "svpp-notary" \
  --apple-id "mkubavat01@gmail.com" \
  --team-id "D5QC3DXKLB"

./scripts/package_macos_release.sh --mode direct --version 1.5.0 --build 1 \
  --notarize --notary-profile svpp-notary
```

### 3. Generate App Store Connect Retina Screenshots (`2880×1800`)
```bash
node apps/svpp-studio/scripts/capture_mas_screenshots.mjs \
  --bin out/build/release/apps/svpp-studio/host/svpp-studio \
  --out-dir out/dist/macos/screenshots
```
Produces 4 native 16:10 Retina (`2880×1800`) PNGs ready for App Store Connect:
1. `01_workbench_dark.png` — Dark theme full workbench (X-Origin Pipe, SimVision Hierarchy + Signals, RTL Source, Causal Schematic, Waveform)
2. `02_waveform_vcs_verdi_dark.png` — Dark theme zoomed VCS/Verdi waveform with C1/C2 cursors, `Δt` + frequency, named marker `M1`, and `1ns` timescale
3. `03_light_hierarchy_copilot.png` — Light theme SimVision hierarchy tree, Waveform, RTL Source, and AI Copilot workbench
4. `04_hicon_coverage_debug.png` — High-Contrast debug view with Coverage & UCIS panel and unoccluded Portal menu
