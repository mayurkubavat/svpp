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

### Promotional Text (`<= 170` chars, 154 chars)

```text
C++23 IEEE 1800-2023 SystemVerilog & UVM 1.2 simulator with svWave 4-state waveforms, svTree hierarchy, svCone X-origin schematics, and offline execution.
```

### What's New in 1.6.0 (Release Notes for App Store Connect)

```text
• Native In-Process App Sandbox Bridge: Replaced the internal loopback socket with WKURLSchemeHandler + WKScriptMessageHandlerWithReply (zero listening network sockets; com.apple.security.network.server removed).
• IEEE 1800-2023 & UVM 1.2 Accuracy Fixes: Fixed parameterized base-class super dispatch, interface-nested classes, typed D::new(args) constructors, submodule interface port aliasing, and package-only class specialization discovery.
• Native macOS File Dialogs: Wired Save Layout (.svppw), Export UCIS XML, Export .gtkw, Export .svpp-session, Compare Traces Browse, and WKWebView file import to native NSOpenPanel / NSSavePanel dialogs.
```

### Keywords (`<= 100` chars, comma-separated, 96 chars)

```text
SystemVerilog,Verilog,UVM,FPGA,ASIC,RTL,waveform,VCD,FST,EDA,simulator,SVA,hardware,verification
```

### Full App Description

```text
SV++ is a native macOS simulator and verification workbench for IEEE 1800-2023 SystemVerilog, Accellera UVM 1.2, and SVA written in C++23. It runs offline on Apple Silicon with no license server, cloud dependency, or telemetry.

SILICON DESIGN & VERIFICATION ENGINE
• C++23 IEEE 1800-2023 Simulator: 4-state (0/1/X/Z) stratified event scheduler, clocking blocks, interfaces and modports, classes, RTL code coverage (Line/Branch/Toggle/FSM + UCIS XML export), and SystemVerilog Assertions (SVA).
• Built-In Accellera UVM 1.2 Library: Unmodified upstream Accellera UVM 1.2 (Apache-2.0) library (`uvm_pkg.sv`, `uvm_macros.svh`, `base/`, `seq/`, `reg/`, `tlm1/`, `tlm2/`, `comps/`, `dap/`) included inside the sandboxed app bundle.
• Offline Built-In Demos & Local Projects: Launch into runnable built-in demos (X-Origin Pipeline Bug, 8-bit Sync Counter, Tri-State Bus Contention) or open local `.sv`, `.svh`, `.v`, `.vcd`, `.fst`, and `.svppw` files, multi-file RTL project folders, and `.gtkw` / `.svpp-session` trace layouts.

svWave — 4-STATE & ANALOG WAVEFORM VIEWER
• Digital & Analog Traces: Retina Canvas rendering with Digital, Analog Step, and Analog Linear display modes, expandable multi-bit buses, 6 radices (Hex, Bin, Unsigned, Signed, Octal, ASCII), custom row heights, color swatches, trace groups, and protocol decoders.
• Cursors & SV Timescale Snapping: Integer SystemVerilog timescale quantization with magnetic 8px edge snapping, primary and secondary cursors (`C1`/`C2`), live Δt and frequency readout, and zero-time delta-cycle inspection.
• Navigation, Overlays & Interchange: Left-to-right drag zoom with `[` / `]` zoom history, right-to-left drag zoom-full, named ruler markers (`M`), value/edge/X-Z search (`Tab` / `Shift+Tab`), SVA overlays, `svDiff` mismatch spans, and `.svppw` / `.gtkw` / `.svpp-session` save/restore via native macOS file dialogs.

svTree, svSource & svCone — HIERARCHY & ROOT-CAUSE DEBUG
• svTree: Collapsible nested design hierarchy tree paired with a 3-column signals table (Name, Kind/Width, Live Value @ C1), live filter bar, multi-select drag-and-drop to `svWave`, and context-menu root-cause actions.
• svSource & svCone: Synchronized RTL source viewer paired with ELK-laid-out driver-cone, active-load, and `X`-origin schematics linking signal transitions directly to `file:line` source locations.
• Live Interactive Debug: Simulation transport controls (Reset, Step Δ, Step Time, Run +50t, Run to End, Rewind), breakpoints, live Force/Deposit/Release, and dockable `svCov` (RTL Code Coverage & UCIS), `svAssert` (SVA), `svDiag` (Diagnostics), `svDebug` (Breakpoints & Forces), and `svUVM` (Hierarchy & Register Inspector) panels.

PRIVATE & NATIVE MACOS WORKBENCH
• Light Default Matching the SV++ Icon: Launches in Graphite Mono Light with `svAgent` toggled off by default; Graphite Mono Dark, Apple Calendar Light/Dark, Silicon Dark, and High Contrast themes remain selectable in the View menu.
• Optional Local `svAgent`: Toggle on (`⌥⌘B`) to connect to a locally running Ollama server on `127.0.0.1:11434`. Never probed at startup, never required, and never contacts external servers.
• Private by Design: Data Not Collected. No accounts, no tracking, no analytics, zero listening sockets, and macOS App Sandbox user-selected file access.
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
1. Launch SV++. The built-in "X-Origin Pipeline Bug" RTL demo (`demo/x_origin_pipe.sv`) compiles and simulates automatically on startup, opening svTree, svWave, svSource, and svCone in Graphite Mono Light with svAgent hidden by default and zero network connections opened.
2. Switch built-in offline demos via the top toolbar demo dropdown or the in-app `Help` menu ("8-bit Sync Counter", "Tri-State Bus Contention", or back to "X-Origin Pipeline Bug").
3. Test svWave controls:
   - Click on the waveform canvas to place C1; Shift+Click to place C2 and view live Δt + frequency.
   - Drag left-to-right on the waveform canvas to zoom in; press `[` to zoom back; drag right-to-left (or press `F`) to fit full trace.
   - Press `M` (or click "+ Marker") to place a named marker flag on the time ruler.
   - Right-click any trace row or svTree signal to open the context menu (Trace Driver Cone, Trace Active Loads, Find X-Origin, Radix, Analog Mode).
4. Test inspection panels via the "View" menu or toolbar icons: svCov (RTL Code Coverage & UCIS export), svDebug (Breakpoints & Forces), svAssert (SVA Assertions), svDiag (Diagnostics), svUVM (Hierarchy & Register Inspector), and the View menu Theme switcher (Graphite Mono Light/Dark, Apple Calendar Light/Dark, Silicon Dark, High Contrast).
5. Test sandboxed file/folder access (optional): Use File -> Open File... (Cmd+O) to open any `.sv`, `.v`, `.vcd`, `.fst`, or `.svppw` file, File -> Open Folder... (Shift+Cmd+O) to open a multi-file RTL / UVM directory (the bundled UVM 1.2 library is loaded from `SV++.app/Contents/share/uvm`), or File -> Import Trace Layout (.gtkw)... to import a GTKWave file. Use File -> Save Layout... (Cmd+S) to export a `.svppw` file via the native macOS Save Panel.

APP SANDBOX ENTITLEMENT JUSTIFICATION:
• `com.apple.security.network.server` REMOVED (Guideline 2.4.5 resolved): In v1.6.0, the Mac App Store build communicates between the embedded `WKWebView` and the native C++23 simulation engine strictly in-process using `WKURLSchemeHandler` (`svpp://app/`) and `WKScriptMessageHandlerWithReply`. The MAS binary imports zero `_bind`/`_listen`/`_accept` symbols and opens zero listening network sockets.
• `com.apple.security.files.user-selected.read-write`: Strictly for user-selected RTL source files/folders (`NSOpenPanel` with security-scoped resources) and exporting waveform layouts (`.svppw`, `.gtkw`, `.svpp-session`) or UCIS coverage reports (`.xml`) via `NSSavePanel`.
• `com.apple.security.network.client`: Used only for optional outbound connections to a user-run local Ollama instance on `127.0.0.1:11434` if the user explicitly toggles `svAgent` on and initiates a check/chat. Zero network connections are made at startup, no external servers are ever contacted, and SV++ runs 100% offline with zero error popups when Ollama is not running.
```

---

## 2. Packaging & Verification Files

| File | Purpose |
| --- | --- |
| `PRIVACY.md` | App Store "Data Not Collected" privacy policy |
| `packaging/macos/Info.plist.in` | Bundle metadata (`com.mayurkubavat.svpp`, `Developer Tools`, `ITSAppUsesNonExemptEncryption = false`, ATS local networking, document types) |
| `packaging/macos/entitlements-mas.plist` | App Store App Sandbox entitlements (`app-sandbox`, `files.user-selected.read-write`, `network.client`; zero `network.server`, `disable-library-validation`, or JIT exceptions) |
| `packaging/macos/entitlements-direct.plist` | Hardened Runtime entitlements for Direct Notarized `.dmg` builds (`disable-library-validation` for CLI user DPI-C/VPI `.dylib` loading) |
| `scripts/package_macos_release.sh` | Builds frontend + C++23 binaries (`-DSVPP_MAS_SANDBOX=ON` for MAS), compiles `Assets.car` + `DT*` metadata, bundles `Contents/share/uvm/*`, vendors non-system `.dylib`s, signs, packs `.pkg`/`.dmg`, and invokes `verify_macos_bundle.sh` |
| `scripts/verify_macos_bundle.sh` | Bundle signature and purity gate (`codesign --verify --deep --strict`, `pkgutil --check-signature`, `otool -L` + `LC_RPATH` check, `Contents/share/uvm`, `Info.plist`, entitlements) |
| `apps/svpp-studio/scripts/capture_mas_screenshots.mjs` | Node + CDP generator producing 4 Light-theme Retina `2880×1800` (16:10) screenshots |
| `.github/workflows/macos-release.yml` | Ephemeral-Keychain CI workflow for tagged or manual MAS `.pkg` and Direct `.dmg` builds |

---

## 3. Local Build, Verification & Release Commands

### 1. Mac App Store (`.pkg`): Build & Verify Locally
```bash
./scripts/package_macos_release.sh --mode mas --version 1.6.0 --build 2

./scripts/verify_macos_bundle.sh \
  --mode mas \
  --app out/dist/macos/mas/SV++.app \
  --pkg out/dist/macos/mas/SV++-1.6.0-mas.pkg
```

Upload to App Store Connect via Apple Transporter or:
```bash
xcrun altool --upload-package out/dist/macos/mas/SV++-1.6.0-mas.pkg \
  --type macos --apple-id 6840538592 --bundle-id com.mayurkubavat.svpp \
  --bundle-version 2 --bundle-short-version-string 1.6.0 \
  --apiKey <KEY_ID> --apiIssuer <ISSUER_ID>
```

### 2. Direct Notarized (`.dmg` with CLI + DPI-C/VPI)
```bash
./scripts/package_macos_release.sh --mode direct --version 1.6.0 --build 2

./scripts/verify_macos_bundle.sh \
  --mode direct \
  --app out/dist/macos/direct/SV++.app \
  --dmg out/dist/macos/direct/SV++-1.6.0-arm64.dmg
```

Store notarization credentials once in Keychain, then build, sign, notarize, and staple:
```bash
xcrun notarytool store-credentials "svpp-notary" \
  --apple-id "mkubavat01@gmail.com" \
  --team-id "D5QC3DXKLB"

./scripts/package_macos_release.sh --mode direct --version 1.6.0 --build 2 \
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
