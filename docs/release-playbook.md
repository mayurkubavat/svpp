# SV++ Release & Store Upload Playbook (macOS, Linux Snap & Windows MSIX)

This playbook records the build, verification, upload, and storefront-update steps used for SV++ releases on Apple App Store Connect, Ubuntu App Center (Snap Store), and Windows MSIX.

---

## 1. Live Store Identifiers (`v1.13.1`)

- **Mac App Store (App Store Connect)**
  - App Name: `SV++` | Bundle ID: `com.mayurkubavat.svpp` | Apple ID: `6840538592` | Team ID: `D5QC3DXKLB`
  - Kit: `packaging/macos/{Info.plist.in,entitlements-mas.plist,entitlements-direct.plist,README.md}`, `scripts/package_macos_release.sh`, `scripts/verify_macos_bundle.sh`, `.github/workflows/macos-release.yml`
- **Ubuntu App Center / Snap Store (`latest/stable`)**
  - Public URL: <https://snapcraft.io/svpp>
  - Install: `sudo snap install svpp` (`svpp` desktop app + `svpp.cli` headless CLI; works on Ubuntu, Debian, Fedora, Arch, and Windows WSL2 with `systemd=true`)
  - Channel: `latest/stable` (`strict` confinement, `amd64` + `arm64`, automated store approval)
  - Kit: `snap/snapcraft.yaml`, `packaging/linux/{com.mayurkubavat.svpp.desktop,com.mayurkubavat.svpp.metainfo.xml,README.md}`, `.github/workflows/linux-snap-release.yml`
- **Windows MSIX (Microsoft Store / Sideload)**
  - Runtime Host: Native Win32 + Microsoft Edge WebView2 (`apps/svpp-studio/host/host_windows.cpp`)
  - Kit: `scripts/package_windows_msix.ps1`, `packaging/windows/`
- **Bundled Verification Libraries (`share/`)**
  - Every release bundle and `cmake --install` prefix ships `share/uvm` (Accellera UVM 1.2), `share/uvm2020` (IEEE 1800.2 UVM 2020), `share/uvm-ms` (mixed-signal UVM-MS), `share/vams` (Verilog-AMS), and `share/cocotb`.

---

## 2. Screenshot Policy (All Stores)

App Store Connect, Snapcraft, and Microsoft Store accept 16:10 Retina PNGs (`2880×1800`). Generate screenshots in the default **Warm Archival Lab (`archival-lab-light`)** light theme (Graphite Mono Light, Dark, and High-Contrast remain optional user-selectable presets) with `svAgent` toggled off so `svTree`, `svWave`, `svSource`, `svCone`, and `svCov` occupy the full window:

```bash
node apps/svpp-studio/scripts/capture_mas_screenshots.mjs \
  --bin out/build/release/apps/svpp-studio/host/svpp-studio \
  --out-dir out/dist/macos/screenshots
```

Outputs:
1. `01_svpp_workbench_light.png`
2. `02_svwave_cursors_light.png`
3. `03_svtree_svcone_light.png`
4. `04_svcov_svdebug_light.png`

---

## 3. Mac App Store Build, Verify & Upload

### Build and Package (`SVPP_MAS_SANDBOX=ON`)
```bash
./scripts/package_macos_release.sh --mode mas --version 1.13.1 --build <N>
```
When `--version` is omitted, `scripts/package_macos_release.sh` reads `PROJECT_VERSION` (`1.13.1`) directly from `CMakeLists.txt`. The script compiles the Vite frontend, builds the C++23 host with `-DSVPP_MAS_SANDBOX=ON -DSVPP_ENABLE_CRAVE=OFF -DSVPP_ENABLE_FC4SC=OFF -DSVPP_ENABLE_LP=OFF -DSVPP_ENABLE_AMS=OFF`, bundles `Contents/share/{uvm,uvm2020,uvm-ms,vams}`, compiles `Assets.car` with `actool`, injects Xcode `DT*` SDK metadata (`DTPlatformName`, `DTSDKName`, `DTXcode`, `DTCompiler`, `LSMinimumSystemVersion`), vendors non-system `.dylib` files, strips external `LC_RPATH` entries, merges provisioning profile team/app IDs at sign time, signs with Apple Distribution + Installer certificates, and packs `.pkg`.

### App Store Entitlements (`packaging/macos/entitlements-mas.plist`)
Keep only:
- `com.apple.security.app-sandbox`
- `com.apple.security.files.user-selected.read-write`
- `com.apple.security.network.client` (outbound-only optional `127.0.0.1:11434` Ollama when user enables `svAgent`)

In MAS mode, UI ↔ C++23 IPC runs strictly in-process via `WKURLSchemeHandler` (`svpp://app/`) and `WKScriptMessageHandlerWithReply` (`svppRpc`). Never add `network.server`, `disable-library-validation`, or JIT entitlements to MAS builds.

### Standalone Verification Gate
```bash
./scripts/verify_macos_bundle.sh --mode mas \
  --app out/dist/macos/mas/SV++.app \
  --pkg out/dist/macos/mas/SV++-1.13.1-mas.pkg
```

### Upload `.pkg` to App Store Connect
```bash
xcrun altool --upload-package out/dist/macos/mas/SV++-1.13.1-mas.pkg \
  --type macos --apple-id 6840538592 --bundle-id com.mayurkubavat.svpp \
  --bundle-version <N> --bundle-short-version-string 1.13.1 \
  --apiKey <KEY_ID> --apiIssuer <ISSUER_ID>
```
Apple Transporter and `.github/workflows/macos-release.yml` execute the same pipeline.

---

## 4. Ubuntu App Center (Snap Store) Build & Publish

### Linux Sandbox Architecture
- **Portal File Dialogs (`apps/svpp-studio/host/host_linux.cpp`):** Uses `GtkFileChooserNative` marshaled onto the GTK main loop (`g_main_context_invoke_full` + mutex/cv, fast path on `g_main_context_is_owner`), routing through `xdg-desktop-portal` under `strict` confinement without needing `classic` approval.
- **FHS & Snap Asset Discovery (`main.cpp`, `studio_controller.cpp`, `cli_cov_uvm.hpp`):** Canonicalizes `/proc/self/exe` (`readlink`), supports `SVPP_DIST_DIR`/`SVPP_SHARE_DIR` and `<prefix>/share/svpp/{dist,uvm,uvm2020,uvm-ms,vams}`, and resolves the live bridge mailbox as `$SNAP_USER_COMMON/live-bridge` -> `$XDG_STATE_HOME/svpp/live-bridge` -> `$HOME/.svpp/live-bridge`.

### Six Ubuntu 24.04 (`core24`) Pitfalls Already Fixed (Do Not Regress)
1. **GCC 13 vs Taskflow `-fno-exceptions`:** GCC 13 rejects `catch(...)` inside `taskflow/core/executor.hpp` under `-fno-exceptions`. Build with Clang.
2. **Clang 18 vs `libstdc++-13` `<expected>`:** Clang 18 sets `__cpp_concepts=201907L`, hiding `std::expected` in `libstdc++-13` (which requires `>= 202002L`). Pin `clang-20` (`noble-updates`) in `snap/snapcraft.yaml`.
3. **CMake 3.28 + Clang + Ninja C++23 module scanning:** Fails with `CMAKE_CXX_COMPILER_CLANG_SCAN_DEPS-NOTFOUND`. Pass `-DCMAKE_CXX_SCAN_FOR_MODULES=OFF`.
4. **`libstdc++` non-`noexcept` `std::deque` move:** `SvaMonitorState` (`libs/svpp_sim/src/kernel_sva_state.hpp`) holds `std::deque<StateBuffer>` and move-only `std::vector<SvaPropAttempt>`. Keep its copy constructor/assignment explicitly `= delete` and move constructor/assignment `= default`.
5. **`gnome-46-2404` WebKitGTK ABI & Snap size:** `extensions: [gnome]` already provides `libwebkit2gtk-4.1`. Do not add `libwebkit2gtk-4.1-dev` to `build-packages` or `libwebkit2gtk-4.1-0` to `stage-packages`. Keep only `libfmt9` and `zlib1g` in `stage-packages` and link against `${SNAPCRAFT_GNOME_SDK}/usr/lib/${CRAFT_ARCH_TRIPLET_BUILD_FOR}`.
6. **Metadata & CI rules:** Keep `license: Proprietary` (capital `P`) in `snap/snapcraft.yaml`, install `$CRAFT_PART_BUILD/apps/svpp/svpp` (real binary, not `sv++` symlink), and in GitHub Actions evaluate `secrets.SNAPCRAFT_STORE_CREDENTIALS != ''` via step `env:` rather than `if:`.

### Method A: Private Local Build on `linux` Host (`amd64`, ~90s, 0 CI Minutes)
Never run `snapcraft remote-build` while `mayurkubavat/svpp` is private (Launchpad requires public source upload). Use the `linux` Ubuntu host (`snapd` + `lxd` + `snapcraft`):

```bash
# 1. Stage clean archive of HEAD onto linux host
git archive --format=tar HEAD | ssh -o ControlPath=none linux 'rm -rf ~/work/svpp-snap && mkdir -p ~/work/svpp-snap && tar -C ~/work/svpp-snap -xf -'

# 2. Pack inside managed core24 LXD container
ssh -o ControlPath=none linux 'export PATH="/snap/bin:$PATH"; cd ~/work/svpp-snap && snapcraft pack --verbosity=brief'

# 3. Copy to Mac and upload to candidate
scp -o ControlPath=none linux:~/work/svpp-snap/svpp_<VER>_amd64.snap out/
snapcraft upload --release=candidate out/svpp_<VER>_amd64.snap

# 4. Smoke test on linux: sudo snap refresh svpp --candidate && svpp.cli --help
# 5. Promote to stable
snapcraft release svpp <REV> stable
snapcraft status svpp
```

### Method B: GitHub Actions CI (`amd64` + `arm64`)
`SNAPCRAFT_STORE_CREDENTIALS` is configured in repository Actions secrets. Trigger `.github/workflows/linux-snap-release.yml` via `gh workflow run linux-snap-release.yml -f channel=candidate` or a `v*.*.*` tag.

---

## 5. Windows MSIX Packaging (`scripts/package_windows_msix.ps1`)

Build the Windows release preset (`svpp.exe`, `svpp-studio.exe`, and `apps/svpp-studio/dist/`), then stage and pack the MSIX bundle with bundled `share/{uvm,uvm2020,uvm-ms,vams}` runtime libraries:

```powershell
# Stage & package SV++-<version>-x64.msix (requires Windows SDK makeappx.exe & optional signtool.exe)
pwsh -File scripts/package_windows_msix.ps1 -Version 1.13.1 -Arch x64

# Optional Authenticode signing with a PFX certificate or thumbprint
pwsh -File scripts/package_windows_msix.ps1 -Version 1.13.1 -Arch x64 -CertThumbprint <THUMBPRINT>
```

Verify the packaged `.msix` launches cleanly on Windows 11 with Microsoft Edge WebView2 Runtime, opens native file dialogs (`IFileOpenDialog` / `IFileSaveDialog`), and runs both `sv++` CLI and UVM 1.2 / UVM 2020 testbenches from the installed `share/` directory.

---

## 6. Storefront Web UI Automation (`chrome-devtools` MCP)

Applies to App Store Connect (`appstoreconnect.apple.com/apps/6840538592`), Snapcraft (`snapcraft.io/svpp/listing`), and Microsoft Partner Center:

1. Attach to the signed-in Chrome session via `chrome-devtools` MCP (`list_pages`, `select_page`, `navigate_page`, `take_snapshot`, `fill`, `click`, `upload_file`). Prefer `take_snapshot` accessibility UIDs over screenshots.
2. **Human-in-the-loop boundary:** Never enter credentials/2FA, accept legal agreements, or click irreversible Submit/Register buttons without explicit user confirmation. Pause on login/ToS pages for the user to complete those steps, then resume on the same tab.
3. **Snapcraft listing quirks:**
   - `/svpp/listing` stays locked until Revision 1 is uploaded (even to `candidate`).
   - Uploading a `.snap` syncs Icon, Title, Summary, Description, and License from `snap/snapcraft.yaml`. Categories (`Development`, `Science`), links, and screenshots are configured in the web UI.
   - Image upload slots validate dimensions asynchronously via `Image.onload` before enabling slot `i+1`; take a snapshot between uploads.
   - After saving and releasing to `stable`, open <https://snapcraft.io/svpp> and run `snapcraft status svpp` to verify the live listing.

---

## 7. Version Bump Checklist (e.g., `v1.13.1` -> `v1.14.0`)

1. Bump version in `CMakeLists.txt`, `apps/svpp-studio/package.json`, `snap/snapcraft.yaml`, `packaging/linux/com.mayurkubavat.svpp.metainfo.xml`, `docs/api/Doxyfile`, `docs/api/Doxyfile.internals`, and `packaging/macos/README.md`.
2. Regenerate API docs and run the documentation gate:
   ```bash
   python3 scripts/gen_api_docs.py
   python3 scripts/verify_api_freeze.py
   python3 scripts/check_docs.py --strict
   ```
3. Regenerate the 4 Light-theme `2880×1800` screenshots with `capture_mas_screenshots.mjs` and inspect each PNG.
4. **macOS:** `package_macos_release.sh --mode mas` -> `verify_macos_bundle.sh` -> `xcrun altool --upload-package` -> update What's New and screenshots in App Store Connect -> user clicks Submit for Review.
5. **Linux Snap:** Pack via `linux` LXD or `.github/workflows/linux-snap-release.yml` -> `snapcraft upload --release=candidate` -> smoke test (`svpp.cli --help` + GUI) -> `snapcraft release svpp <REV> stable` -> update screenshots on `snapcraft.io/svpp/listing` if changed -> verify live at <https://snapcraft.io/svpp>.
6. **Windows MSIX:** Run `scripts/package_windows_msix.ps1` -> verify signed `.msix` install & WebView2 launch -> upload to Partner Center.
