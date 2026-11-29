# SV++ Release & Store Upload Playbook (macOS App Store + Ubuntu App Center)

This playbook records the build, verification, upload, and storefront-update steps used for SV++ releases on Apple App Store Connect and Ubuntu App Center (Snap Store).

---

## 1. Live Store Identifiers (`v1.5.0`)

- **Mac App Store (App Store Connect)**
  - App Name: `SV++` | Bundle ID: `com.mayurkubavat.svpp` | Apple ID: `6840538592` | Team ID: `D5QC3DXKLB`
  - Kit: `packaging/macos/{Info.plist.in,entitlements-mas.plist,entitlements-direct.plist,README.md}`, `scripts/package_macos_release.sh`, `scripts/verify_macos_bundle.sh`, `.github/workflows/macos-release.yml`
- **Ubuntu App Center / Snap Store (`latest/stable`)**
  - Public URL: <https://snapcraft.io/svpp>
  - Install: `sudo snap install svpp` (`svpp` desktop app + `svpp.cli` headless CLI; works on Ubuntu, Debian, Fedora, Arch, and Windows WSL2 with `systemd=true`)
  - Channel: `latest/stable` (`1.5.0`, Rev 1, `amd64`, `4.0 MB`, `strict` confinement, automated store approval)
  - Kit: `snap/snapcraft.yaml`, `packaging/linux/{com.mayurkubavat.svpp.desktop,com.mayurkubavat.svpp.metainfo.xml,README.md}`, `.github/workflows/linux-snap-release.yml`
  - Reference commits on `main`: `7898e80`, `26240dc`, `dbb2346`, `08c8e34`, `133f107`, `1e99ed9`

---

## 2. Screenshot Policy (Both Stores)

Both App Store Connect and Snapcraft accept 16:10 Retina PNGs (`2880×1800`). Always generate screenshots in **Graphite Mono Light (`graphite-mono-light`)** matching the SV++ icon, with `svAgent` toggled off so `svTree`, `svWave`, `svSource`, `svCone`, and `svCov` occupy the full window:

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
./scripts/package_macos_release.sh --mode mas --version <X.Y.Z> --build <N>
```
This compiles the Vite frontend, builds the C++23 host with `-DSVPP_MAS_SANDBOX=ON` (checked by `MasPurityAuditZeroForbiddenApis`), bundles `Contents/share/uvm/*`, compiles `Assets.car` with `actool`, injects Xcode `DT*` SDK metadata (`DTPlatformName`, `DTSDKName`, `DTXcode`, `DTCompiler`, `LSMinimumSystemVersion`), vendors non-system `.dylib` files, strips external `LC_RPATH` entries, signs with Apple Distribution + Installer certificates, and packs `.pkg`.

### App Store Entitlements (`entitlements-mas.plist`)
Keep only:
- `com.apple.security.app-sandbox`
- `com.apple.security.files.user-selected.read-write`
- `com.apple.security.network.server` (`127.0.0.1` loopback bridge only)
- `com.apple.security.network.client` (loopback bridge + optional `127.0.0.1:11434` Ollama)

Never add `disable-library-validation` or JIT entitlements to MAS builds.

### Standalone Verification Gate
```bash
./scripts/verify_macos_bundle.sh --mode mas \
  --app out/dist/macos/mas/SV++.app \
  --pkg out/dist/macos/mas/SV++-<X.Y.Z>-mas.pkg
```

### Upload `.pkg` to App Store Connect
```bash
xcrun altool --upload-package out/dist/macos/mas/SV++-<X.Y.Z>-mas.pkg \
  --type macos --apple-id 6840538592 --bundle-id com.mayurkubavat.svpp \
  --bundle-version <N> --bundle-short-version-string <X.Y.Z> \
  --apiKey <KEY_ID> --apiIssuer <ISSUER_ID>
```
Apple Transporter and `.github/workflows/macos-release.yml` execute the same pipeline.

---

## 4. Ubuntu App Center (Snap Store) Build & Publish

### Linux Sandbox Architecture
- **Portal File Dialogs (`apps/svpp-studio/host/host_linux.cpp`):** Uses `GtkFileChooserNative` marshaled onto the GTK main loop (`g_main_context_invoke_full` + mutex/cv, fast path on `g_main_context_is_owner`), routing through `xdg-desktop-portal` under `strict` confinement without needing `classic` approval.
- **FHS & Snap Asset Discovery (`main.cpp`, `studio_controller.cpp`, `cli_cov_uvm.hpp`):** Canonicalizes `/proc/self/exe` (`readlink`), supports `SVPP_DIST_DIR`/`SVPP_SHARE_DIR` and `<prefix>/share/svpp/{dist,uvm}`, and resolves the live bridge mailbox as `$SNAP_USER_COMMON/live-bridge` -> `$XDG_STATE_HOME/svpp/live-bridge` -> `$HOME/.svpp/live-bridge`.

### Six Ubuntu 24.04 (`core24`) Pitfalls Already Fixed (Do Not Regress)
1. **GCC 13 vs Taskflow `-fno-exceptions`:** GCC 13 rejects `catch(...)` inside `taskflow/core/executor.hpp` under `-fno-exceptions`. Build with Clang.
2. **Clang 18 vs `libstdc++-13` `<expected>`:** Clang 18 sets `__cpp_concepts=201907L`, hiding `std::expected` in `libstdc++-13` (which requires `>= 202002L`). Pin `clang-20` (`noble-updates`) in `snap/snapcraft.yaml`.
3. **CMake 3.28 + Clang + Ninja C++23 module scanning:** Fails with `CMAKE_CXX_COMPILER_CLANG_SCAN_DEPS-NOTFOUND`. Pass `-DCMAKE_CXX_SCAN_FOR_MODULES=OFF`.
4. **`libstdc++` non-`noexcept` `std::deque` move:** `SvaMonitorState` (`libs/svpp_sim/src/kernel_internal.hpp`) holds `std::deque<StateBuffer>` and move-only `std::vector<SvaPropAttempt>`. Keep its copy constructor/assignment explicitly `= delete` and move constructor/assignment `= default`.
5. **`gnome-46-2404` WebKitGTK ABI & Snap size:** `extensions: [gnome]` already provides `libwebkit2gtk-4.1`. Do not add `libwebkit2gtk-4.1-dev` to `build-packages` or `libwebkit2gtk-4.1-0` to `stage-packages` (staging apt WebKitGTK breaks Pango/GLib linking and adds ~180 MB). Keep only `libfmt9` and `zlib1g` in `stage-packages` and link against `${SNAPCRAFT_GNOME_SDK}/usr/lib/${CRAFT_ARCH_TRIPLET_BUILD_FOR}`. Result: ~4.0 MB `.snap` passing all 4 Snapcraft linters (`classic`, `gpu`, `library`, `metadata`).
6. **Metadata & CI rules:** Keep `license: Proprietary` (capital `P`) in `snap/snapcraft.yaml`, install `$CRAFT_PART_BUILD/apps/svpp/svpp` (real binary, not `sv++` symlink), and in GitHub Actions evaluate `secrets.SNAPCRAFT_STORE_CREDENTIALS != ''` via step `env:` rather than `if:`.

### Method A: Private Local Build on `linux` Host (`amd64`, ~90s, 0 CI Minutes)
Never run `snapcraft remote-build` while `mayurkubavat/svpp` is private (Launchpad requires public source upload). Use the `linux` Ubuntu host (`snapd` + `lxd` + `snapcraft 9.2.2`, passing `-o ControlPath=none` if ControlMaster caches old groups):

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
`SNAPCRAFT_STORE_CREDENTIALS` is configured in repository Actions secrets. Trigger `.github/workflows/linux-snap-release.yml` via `gh workflow run linux-snap-release.yml -f channel=candidate` or a `v*.*.*` tag. (For private repos, monthly CI quota resets on the 1st of each month; run once after reset to publish `arm64` alongside `amd64`.)

---

## 5. Storefront Web UI Automation (`chrome-devtools` MCP)

Applies to both App Store Connect (`appstoreconnect.apple.com/apps/6840538592`) and Snapcraft (`snapcraft.io/svpp/listing`):

1. Attach to the signed-in Chrome session via `chrome-devtools` MCP (`list_pages`, `select_page`, `navigate_page`, `take_snapshot`, `fill`, `click`, `upload_file`). Prefer `take_snapshot` accessibility UIDs over screenshots.
2. **Human-in-the-loop boundary:** Never enter credentials/2FA, accept legal agreements, or click irreversible Submit/Register buttons without explicit user confirmation. Pause on login/ToS pages for the user to complete those steps, then resume on the same tab.
3. **Snapcraft listing quirks:**
   - `/svpp/listing` stays locked until Revision 1 is uploaded (even to `candidate`).
   - Uploading a `.snap` syncs Icon, Title, Summary, Description, and License from `snap/snapcraft.yaml`. Categories (`Development`, `Science`), links, and screenshots are configured in the web UI.
   - Image upload slots validate dimensions asynchronously via `Image.onload` before enabling slot `i+1`; take a snapshot between uploads.
   - After saving and releasing to `stable`, open <https://snapcraft.io/svpp> and run `snapcraft status svpp` to verify the live listing.
4. **Public URL note:** While `mayurkubavat/svpp` is private, links to `github.com/mayurkubavat/svpp`, `/issues`, and `PRIVACY.md` return 404 to external visitors until either the repo becomes public or a public landing/support repo is linked.

---

## 6. Version Bump Checklist (e.g., `v1.6.0`)

1. Bump version in `CMakeLists.txt`, `apps/svpp-studio/package.json`, `snap/snapcraft.yaml`, `packaging/linux/com.mayurkubavat.svpp.metainfo.xml`, and `packaging/macos/README.md`.
2. Regenerate the 4 Light-theme `2880×1800` screenshots with `capture_mas_screenshots.mjs` and inspect each PNG.
3. Update store copy in `packaging/macos/README.md`, `packaging/linux/README.md`, and `snap/snapcraft.yaml`, then run `paper-sheen-lint`.
4. **macOS:** `package_macos_release.sh --mode mas` -> `verify_macos_bundle.sh` -> `xcrun altool --upload-package` -> update What's New and screenshots in App Store Connect -> user clicks Submit for Review.
5. **Linux Snap:** Pack via `linux` LXD or `.github/workflows/linux-snap-release.yml` -> `snapcraft upload --release=candidate` -> smoke test (`svpp.cli --help` + GUI) -> `snapcraft release svpp <REV> stable` -> update screenshots on `snapcraft.io/svpp/listing` if changed -> verify live at <https://snapcraft.io/svpp>.
