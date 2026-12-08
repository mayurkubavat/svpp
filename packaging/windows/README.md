# Microsoft Store Submission Kit (`SV++`, Windows MSIX)

No secrets live in this repository. Partner Center publisher values (`SVPP_MSIX_IDENTITY_NAME`, `SVPP_MSIX_PUBLISHER`) and optional automated upload credentials live in GitHub Actions Repository Variables / Secrets or local packaging flags.

---

## 1. Microsoft Partner Center Listing Metadata (Copy-Paste Ready)

| Field | Value | Notes |
| --- | --- | --- |
| **Product Name** | `SV++` | Reserve under Partner Center → Apps and games → New product |
| **Short Description** | `C++23 SystemVerilog & UVM 1.2 simulator and waveform workbench` | Concise summary |
| **Category** | `Developer tools` | Subcategory: `Utilities` or `Design tools` |
| **Price** | `Free` | No in-app purchases or subscriptions |
| **Age Rating (IARC)** | `Everyone / 3+` | Offline developer tool; no UGC, ads, or data sharing |
| **Privacy Policy URL** | `https://github.com/mayurkubavat/svpp/blob/main/PRIVACY.md` | Data Not Collected |
| **Website** | `https://github.com/mayurkubavat/svpp` | Project homepage |
| **Support URL** | `https://github.com/mayurkubavat/svpp/issues` | Bug tracker and support |
| **Package Format** | `MSIX` (`x64`) | Signed by Microsoft Store on ingestion (no external Authenticode cert required) |
| **Min OS Version** | `Windows 10 version 2004 (10.0.19041.0)` | Uses Evergreen WebView2 runtime (built into Windows 11 and modern Windows 10) |

### Store Description

```text
SV++ is a native Windows IEEE 1800-2023 SystemVerilog, UVM 1.2, SVA, and UPF 3.1 simulator and verification workbench built in C++23. It runs locally with no license server, cloud dependency, or telemetry.

• C++23 Simulator + Bundled UVM 1.2: 4-state stratified scheduler, interfaces and modports, classes, SVA, RTL code coverage (Line/Branch/Toggle/FSM + UCIS XML export), and bundled Accellera UVM 1.2 + RAL library.
• svWave Waveform Viewer: Digital and Analog Step/Linear traces, SystemVerilog timescale snapping, dual cursors (C1/C2), named markers, edge and value search, protocol decoders, svDiff mismatch spans, and .svppw / .gtkw layout interchange.
• svTree, svSource & svCone: Split hierarchy tree and signals table, synchronized RTL source viewer, causal driver/load and X-origin schematics, live simulation transport, breakpoints, Force/Deposit/Release, simulation rewind, and svCov, svAssert, svDiag, svDebug, and svUVM panels.
• Desktop GUI + CLI Included: Launch SV++ from the Start Menu or run headless simulations from PowerShell or Command Prompt via `svpp`.
• Optional Local svAgent: Hidden by default; toggle on to connect to a local Ollama instance on 127.0.0.1:11434 with no remote servers.
```

### Certification Notes (`runFullTrust` Justification)

Copy this into **Notes for certification** in Partner Center:

```text
SV++ is an offline, local IEEE 1800-2023 SystemVerilog and UVM 1.2 simulator and waveform workbench. No account, login, license key, or internet connection is required.

JUSTIFICATION FOR runFullTrust:
• SV++ compiles and simulates user-selected SystemVerilog / Verilog RTL project folders (`.sv`, `.svh`, `.v`, `.vcd`, `.fst`, `.svppw`) via standard Windows File Open/Save dialogs and provides the `svpp.exe` command-line simulator via AppExecutionAlias.
• The embedded WebView2 UI communicates strictly with an in-process loopback HTTP/SSE server bound to `127.0.0.1` only (never `0.0.0.0`) and stores WebView2 profile data under `%LOCALAPPDATA%\SVpp\WebView2`.
• Optional `svAgent` is disabled by default and never connects to remote servers; when explicitly enabled by the user, it only talks to a local Ollama server on `127.0.0.1:11434`.

QUICK VERIFICATION STEPS (OFFLINE, < 2 MINUTES):
1. Launch SV++ from the Start Menu. The built-in "X-Origin Pipeline Bug" RTL demo compiles and simulates automatically on startup, opening svTree, svWave, svSource, and svCone in Graphite Mono Light.
2. Switch demos via the top toolbar dropdown ("8-bit Sync Counter", "Tri-State Bus Contention").
3. Click on svWave to place cursor C1, Shift+Click to place C2, drag left-to-right to zoom, and right-click any signal to trace Driver Cone, Active Loads, or Find X-Origin.
4. Optionally open PowerShell and run `svpp --version` to verify the bundled CLI execution alias.
```

---

## 2. One-Time Microsoft Partner Center Setup

1. Sign in at <https://partner.microsoft.com/> and enroll in the **Windows** developer program (**Account settings → Programs → Windows → Get started**).
2. Under **Apps and games → New product**, reserve the name **`SV++`**.
3. Open **Product management → Product identity** and copy:
   - **Package/Identity/Name** (for example `12345MayurKubavat.SVpp`)
   - **Package/Identity/Publisher** (for example `CN=XXXXXXXX-XXXX-XXXX-XXXX-XXXXXXXXXXXX`)
   - **Package/Properties/PublisherDisplayName** (`Mayur Kubavat`)
4. Save those values as GitHub Actions Repository Variables (non-secret) in `mayurkubavat/svpp`:
   - `SVPP_MSIX_IDENTITY_NAME`
   - `SVPP_MSIX_PUBLISHER`
   - `SVPP_MSIX_PUBLISHER_DISPLAY_NAME`
5. *(Optional CI auto-upload)* Associate an Entra ID tenant in Partner Center → **Account settings → User management → Microsoft Entra applications**, grant **Manager** role, and store `MSSTORE_TENANT_ID`, `MSSTORE_CLIENT_ID`, `MSSTORE_CLIENT_SECRET`, `MSSTORE_SELLER_ID`, and `MSSTORE_APP_ID` as GitHub Actions Encrypted Secrets.

---

## 3. Local Windows Build, Packaging & WACK Validation

On a Windows 10/11 `x64` machine (Developer PowerShell for VS 2022+ with Ninja, Node 22, and Windows 10/11 SDK):

```powershell
# 1. Build frontend dist/
Push-Location apps\svpp-studio
npm ci
npm run build
Pop-Location

# 2. Download Microsoft.Web.WebView2 NuGet package once (e.g. via nuget.exe or curl)
#    Extract to out\deps\webview2 so build\native\include\WebView2.h exists.

# 3. Configure & build C++23 Release binaries
cmake -B out\build\windows-release -G Ninja `
  -DCMAKE_BUILD_TYPE=Release `
  -DSVPP_BUILD_TESTS=OFF `
  -DSVPP_ENABLE_CRAVE=OFF `
  -DSVPP_ENABLE_FC4SC=OFF `
  -DSVPP_ENABLE_LP=OFF `
  -DSVPP_ENABLE_AMS=OFF `
  -DSVPP_USE_STATIC_FMT=ON `
  -DSVPP_WEBVIEW2_DIR="$(Resolve-Path out\deps\webview2)"
cmake --build out\build\windows-release --target svpp svpp-studio

# 4. Pack & verify MSIX (add -SelfSign to test sideloading locally)
pwsh -File scripts\package_windows_msix.ps1 `
  -Version "1.7.0" `
  -Arch "x64" `
  -IdentityName "<PartnerCenterIdentityName>" `
  -Publisher "CN=<PartnerCenterPublisherGuid>" `
  -PublisherDisplayName "Mayur Kubavat" `
  -SelfSign
```

Before your first Partner Center upload, run **Windows App Certification Kit (WACK)** (`appcert.exe` or GUI) on the signed `.msix` to verify manifest schema, visual assets, and DLL dependencies. For the actual Store submission upload, omit `-SelfSign` (or upload the unsigned/self-signed `.msix` — Microsoft Store signs it with its trusted Store certificate during ingestion).
