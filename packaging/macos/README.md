# macOS Distribution, Signing & App Store Connect Submission Kit (`com.mayurkubavat.svpp`)

No secrets live in this repository. Signing certificates and private keys stay in your macOS Keychain (locally) or GitHub Actions Encrypted Secrets (in CI). For the full cross-store release and Chrome automation playbook, see [`docs/release-playbook.md`](../../docs/release-playbook.md).

---

## 1. App Store Connect Submission Kit (Copy-Paste Ready)

### Core App Metadata

| Field | Value | Limit / Notes |
| --- | --- | --- |
| **App Name** | `SV++` | <= 30 chars (4 chars) |
| **Subtitle** | `SystemVerilog & UVM Simulator` | <= 30 chars (29 chars) |
| **Bundle ID** | `com.mayurkubavat.svpp` | Matches `Info.plist.in` and provisioning profile |
| **Apple ID** | `6840538592` | App Store Connect numeric app ID |
| **Team ID** | `D5QC3DXKLB` | Apple Developer Team ID |
| **SKU** | `com.mayurkubavat.svpp` | Internal unique SKU |
| **Primary Category** | `Developer Tools` | `public.app-category.developer-tools` |
| **Secondary Category** | `Productivity` | Optional secondary category |
| **Age Rating** | `4+` | None across all content descriptors; no unrestricted web access or UGC |
| **Export Compliance** | `No` (`ITSAppUsesNonExemptEncryption = false`) | Uses no non-exempt encryption |
| **Privacy Nutrition Label** | `Data Not Collected` | No data collected across all Apple categories |
| **Support URL** | `https://github.com/mayurkubavat/svpp/issues` | Support and bug tracker |
| **Privacy Policy URL** | `https://github.com/mayurkubavat/svpp/blob/main/PRIVACY.md` | Root `PRIVACY.md` |
| **Copyright** | `© 2026 Mayur Kubavat` | Matches `NSHumanReadableCopyright` |

### Promotional Text (`<= 170` chars, 150 chars)

```text
C++23 IEEE 1800-2023 SystemVerilog & UVM 1.2 simulator with svWave 4-state waveforms, svTree hierarchy, svCone X-origin schematics, and offline execution.
```

### Keywords (`<= 100` chars, comma-separated, 96 chars)

```text
SystemVerilog,Verilog,UVM,FPGA,ASIC,RTL,waveform,VCD,FST,EDA,simulator,SVA,hardware,verification
```

### Full App Description

```text
SV++ is a native macOS simulator and verification workbench for IEEE 1800-2023 SystemVerilog, UVM 1.2, SVA, and UPF 3.1 written in C++23. It runs offline on Apple Silicon with no license server, cloud dependency, or telemetry.

SILICON DESIGN & VERIFICATION ENGINE
• C++23 IEEE 1800-2023 Simulator: 4-state (0/1/X/Z) stratified event scheduler, clocking blocks, interfaces and modports, classes, constrained-random verification (CRV), functional and RTL code coverage (Line/Branch/Toggle/FSM + UCIS XML export), SystemVerilog Assertions (SVA), and IEEE 1801 UPF 3.1 low-power analysis.
• Built-In Accellera UVM 1.2 + RAL Library: Unmodified upstream Accellera UVM 1.2 (Apache-2.0) library (`uvm_pkg.sv`, `uvm_macros.svh`, `base/`, `seq/`, `reg/`, `tlm1/`, `tlm2/`, `comps/`, `dap/`) included inside the sandboxed app bundle.
• Offline Built-In Demos & Local Projects: Launch into runnable built-in demos (X-Origin Pipeline Bug, 4-bit Sync Counter, Tri-State Bus Contention) or open local `.sv`, `.svh`, `.v`, `.vcd`, `.fst`, `.gtkw`, and `.svppw` files and multi-file RTL project folders.

svWave — 4-STATE & ANALOG WAVEFORM VIEWER
• Digital & Analog Traces: Retina Canvas rendering with Digital, Analog Step, and Analog Linear display modes, expandable multi-bit buses, 6 radices (Hex, Bin, Unsigned, Signed, Octal, ASCII), custom row heights, color swatches, trace groups, and protocol decoders.
• Cursors & SV Timescale Snapping: Integer SystemVerilog timescale quantization with magnetic 8px edge snapping, primary and secondary cursors (`C1`/`C2`), live Δt and frequency readout, and zero-time delta-cycle inspection.
• Navigation, Overlays & Interchange: Left-to-right drag zoom with `[` / `]` zoom history, right-to-left drag zoom-full, named ruler markers (`M`), value/edge/X-Z search (`Tab` / `Shift+Tab`), SVA/UPF overlays, `svDiff` mismatch spans, and `.svppw` / `.gtkw` / `.svpp-session` save/restore.

svTree, svSource & svCone — HIERARCHY & ROOT-CAUSE DEBUG
• svTree: Collapsible nested design hierarchy tree paired with a 3-column signals table (Name, Kind/Width, Live Value @ C1), live filter bar, multi-select drag-and-drop to `svWave`, and context-menu root-cause actions.
• svSource & svCone: Synchronized RTL source viewer paired with ELK-laid-out driver-cone, active-load, and `X`-origin schematics linking signal transitions directly to `file:line` source locations.
• Live Interactive Debug: Simulation transport controls (Reset, Step Δ, Step Time, Run +50t, Run to End, Rewind), breakpoints, live Force/Deposit/Release, and dockable `svCov` (Coverage & UCIS), `svPower` (UPF 3.1), `svAssert` (SVA), `svDiag` (Diagnostics), `svDebug` (Breakpoints & Forces), and `svUVM` (UVM & RAL) panels.

PRIVATE & NATIVE MACOS WORKBENCH
• Light Default Matching the SV++ Icon: Launches in Graphite Mono Light with `svAgent` toggled off by default; Graphite Mono Dark and High Contrast presets remain selectable in the toolbar.
• Optional Local `svAgent`: Toggle on (`⌥⌘B`) to connect to a locally running Ollama server on `127.0.0.1:11434`. Never required and never contacts external servers.
• Private by Design: Data Not Collected. No accounts, no tracking, no analytics, and macOS App Sandbox user-selected file access.
```

### App Privacy ("Nutrition Label")

Select **"No, we do not collect data from this app"** in App Store Connect (`Data Not Collected`). See root [`PRIVACY.md`](../../PRIVACY.md) for the full policy text published at:
`https://github.com/mayurkubavat/svpp/blob/main/PRIVACY.md`

### EU Digital Services Act (DSA) Trader Status Notes

When distributing in the European Union App Store, App Store Connect requires declaring trader status under EU DSA Articles 30–31:
- **Free / non-commercial individual developer:** Declare **"This is not a trader account"** (non-trader status; personal contact address and phone are not displayed on the EU storefront).
- **Paid app or commercial entity:** Declare **"This is a trader account"** and verify public contact email, phone number, and business address in App Store Connect → Business → Compliance before submitting for EU regions.

### App Review Notes (Copy-Paste Ready)

```text
SV++ is an offline, on-device IEEE 1800-2023 SystemVerilog and UVM 1.2 simulator and waveform workbench. No account, login, license key, or internet connection is required.

QUICK VERIFICATION STEPS (OFFLINE, < 2 MINUTES):
1. Launch SV++. The built-in "X-Origin Pipeline Bug" RTL demo (`demo/x_origin_pipe.sv`) compiles and simulates automatically on startup, opening svTree, svWave, svSource, and svCone in Graphite Mono Light with svAgent hidden by default.
2. Switch built-in offline demos via the "Demos" menu ("4-bit Sync Counter", "Tri-State Bus Contention", or back to "X-Origin Pipeline Bug").
3. Test svWave controls:
   - Click on the waveform canvas to place C1; Shift+Click to place C2 and view live Δt + frequency.
   - Drag left-to-right on the waveform canvas to zoom in; press `[` to zoom back; drag right-to-left (or press `F`) to fit full trace.
   - Press `M` (or click "+ Marker") to place a named marker flag on the time ruler.
   - Right-click any trace row or svTree signal to open the context menu (Trace Driver Cone, Trace Active Loads, Find X-Origin, Radix, Analog Mode).
4. Test inspection panels via the "View" menu: svCov (Coverage & UCIS), svDebug (Breakpoints & Forces), svPower (UPF 3.1 Power), svAssert (SVA Assertions), svUVM (UVM & RAL), and Theme switcher (Light / Dark / High Contrast).
5. Test sandboxed file/folder access (optional): Use File -> Open File... (Cmd+O) to open any `.sv`, `.v`, `.vcd`, `.fst`, `.gtkw`, or `.svppw` file, or File -> Open Folder... (Shift+Cmd+O) to open a multi-file RTL / UVM directory (the bundled UVM 1.2 library is loaded from `SV++.app/Contents/share/uvm`). Use File -> Save svWave Layout... (Cmd+S) to export a `.svppw` file via the native macOS Save Panel.

APP SANDBOX ENTITLEMENT JUSTIFICATION:
• `com.apple.security.files.user-selected.read-write`: Strictly for user-selected RTL source files/folders (`NSOpenPanel` with security-scoped resources) and exporting waveform layouts (`.svppw`) or coverage reports (`.xml`) via `NSSavePanel`.
• `com.apple.security.network.server`: The native C++23 host runs an internal HTTP/SSE bridge bound strictly to localhost `127.0.0.1` (default port 7474 with automatic ephemeral loopback fallback; never `0.0.0.0`) so the embedded `WKWebView` communicates with the local simulation engine.
• `com.apple.security.network.client`: Used solely by the embedded `WKWebView` to reach the internal `127.0.0.1` simulation bridge and, if the user toggles `svAgent` on, an optional local Ollama server at `127.0.0.1:11434`. No external connections are made, and SV++ works offline with no error popups when Ollama is not running.
```

---

## 2. Packaging & Verification Files

| File | Purpose |
| --- | --- |
| `PRIVACY.md` | App Store "Data Not Collected" privacy policy |
| `packaging/macos/Info.plist.in` | Bundle metadata (`com.mayurkubavat.svpp`, `Developer Tools`, `ITSAppUsesNonExemptEncryption = false`, ATS local networking, document types) |
| `packaging/macos/entitlements-mas.plist` | App Store App Sandbox entitlements (`app-sandbox`, `files.user-selected.read-write`, `network.server`, `network.client`; no `disable-library-validation` or JIT exceptions) |
| `packaging/macos/entitlements-direct.plist` | Hardened Runtime entitlements for Direct Notarized `.dmg` builds (`disable-library-validation` for CLI user DPI-C/VPI `.dylib` loading) |
| `scripts/package_macos_release.sh` | Builds frontend + C++23 binaries (`-DSVPP_MAS_SANDBOX=ON` for MAS), compiles `Assets.car` + `DT*` metadata, bundles `Contents/share/uvm/*`, vendors non-system `.dylib`s, signs, packs `.pkg`/`.dmg`, and invokes `verify_macos_bundle.sh` |
| `scripts/verify_macos_bundle.sh` | Bundle signature and purity gate (`codesign --verify --deep --strict`, `pkgutil --check-signature`, `otool -L` + `LC_RPATH` check, `Contents/share/uvm`, `Info.plist`, entitlements) |
| `apps/svpp-studio/scripts/capture_mas_screenshots.mjs` | Node + CDP generator producing 4 Light-theme Retina `2880×1800` (16:10) screenshots |
| `.github/workflows/macos-release.yml` | Ephemeral-Keychain CI workflow for tagged or manual MAS `.pkg` and Direct `.dmg` builds |

---

## 3. Local Build, Verification & Release Commands

### 1. Mac App Store (`.pkg`): Build & Verify Locally
```bash
./scripts/package_macos_release.sh --mode mas --version 1.5.0 --build 1

./scripts/verify_macos_bundle.sh \
  --mode mas \
  --app out/dist/macos/mas/SV++.app \
  --pkg out/dist/macos/mas/SV++-1.5.0-mas.pkg
```

Upload to App Store Connect via Apple Transporter or:
```bash
xcrun altool --upload-package out/dist/macos/mas/SV++-1.5.0-mas.pkg \
  --type macos --apple-id 6840538592 --bundle-id com.mayurkubavat.svpp \
  --bundle-version 1 --bundle-short-version-string 1.5.0 \
  --apiKey <KEY_ID> --apiIssuer <ISSUER_ID>
```

### 2. Direct Notarized (`.dmg` with CLI + DPI-C/VPI)
```bash
./scripts/package_macos_release.sh --mode direct --version 1.5.0 --build 1

./scripts/verify_macos_bundle.sh \
  --mode direct \
  --app out/dist/macos/direct/SV++.app \
  --dmg out/dist/macos/direct/SV++-1.5.0-arm64.dmg
```

Store notarization credentials once in Keychain, then build, sign, notarize, and staple:
```bash
xcrun notarytool store-credentials "svpp-notary" \
  --apple-id "mkubavat01@gmail.com" \
  --team-id "D5QC3DXKLB"

./scripts/package_macos_release.sh --mode direct --version 1.5.0 --build 1 \
  --notarize --notary-profile svpp-notary
```

### 3. Generate Light-Theme Store Retina Screenshots (`2880×1800`)
```bash
node apps/svpp-studio/scripts/capture_mas_screenshots.mjs \
  --bin out/build/release/apps/svpp-studio/host/svpp-studio \
  --out-dir out/dist/macos/screenshots
```
Produces 4 Light-theme 16:10 Retina (`2880×1800`) PNGs with `svAgent` closed for both App Store Connect and Snapcraft (`snapcraft.io/svpp`):
1. `01_svpp_workbench_light.png`: Light theme full workbench (`svTree`, `svWave`, `svSource`, `svCone`).
2. `02_svwave_cursors_light.png`: Light theme focused `svWave` and `svSource` layout showing zoomed 4-state traces, `C1`/`C2` cursors, `Δt` and frequency readout, named marker `M1`, and `1ns` timescale.
3. `03_svtree_svcone_light.png`: Light theme showing `svTree` hierarchy/signals alongside `svWave` and the `svCone` causal X-origin schematic.
4. `04_svcov_svdebug_light.png`: Light theme showing `svCov` (Coverage & UCIS) and `svDebug` (Breakpoints & Forces) with an unoccluded `Evidence` menu.
