# Ubuntu App Center / Snap Store Submission Kit (`svpp`)

Zero secrets are stored in this repository. Snap Store publishing credentials live only in GitHub Actions Encrypted Secrets (`SNAPCRAFT_STORE_CREDENTIALS`) or local `snapcraft` sessions.

---

## 1. Snap Store Listing Metadata (Copy-Paste Ready)

| Field | Value | Notes |
| --- | --- | --- |
| **Snap Name** | `svpp` | Registered at `dashboard.snapcraft.io` |
| **Title** | `SV++` | Shown in Ubuntu App Center |
| **Summary** | `Pure C++23 SystemVerilog & UVM 1.2 simulator and waveform workbench` | `<= 78` chars (67 chars) |
| **Primary Category** | `Development` | Secondary: `Science` / `Engineering` |
| **Confinement** | `strict` | Instant automated store review; uses `GtkFileChooserNative` (`xdg-desktop-portal`) |
| **Base** | `core24` | Ubuntu 24.04 LTS runtime + GNOME extension (`webkit2gtk-4.1`) |
| **Architectures** | `amd64`, `arm64` | Built automatically in `.github/workflows/linux-snap-release.yml` |
| **Website / Source** | `https://github.com/mayurkubavat/svpp` | Public homepage |
| **Contact / Issues** | `https://github.com/mayurkubavat/svpp/issues` | Support & bug tracker |
| **Privacy Policy** | `https://github.com/mayurkubavat/svpp/blob/main/PRIVACY.md` | Data Not Collected |

### Store Description

```text
SV++ is a native IEEE 1800-2023 SystemVerilog, UVM 1.2, SVA, and UPF 3.1 verification workbench powered by a pure C++23 clean-room simulation engine — running 100% locally with zero cloud dependencies, zero license servers, and zero telemetry.

• Pure C++23 Simulator + Bundled UVM 1.2: Full 4-state stratified scheduler, interfaces/modports, classes, SVA, UPF 3.1, and bundled pure-SystemVerilog UVM 1.2 + RAL library.
• VCS/Verdi-Grade Waveform Viewer: Digital + Analog Step/Linear traces, SV timescale snapping, dual cursors (C1/C2), named markers, search, VaporView 1–6 recolors, and .svppw layouts.
• SimVision-Style Explorer & Causal Debug: Split hierarchy tree, ELK.js causal X-origin schematics, live simulation transport, breakpoints, signal Force/Deposit/Release, and Coverage/Power/Assertions/Diagnostics panels.
• Desktop GUI + CLI Included: Launch SV++ Studio from Ubuntu App Center (`svpp`) or run headless simulations from the terminal (`svpp.cli`).
• Optional Local AI Copilot: Optionally connects to local Ollama on 127.0.0.1:11434 — never required, zero remote servers.
```

---

## 2. One-Time Snap Store Publisher Setup

1. Sign in with an **Ubuntu One** account at <https://dashboard.snapcraft.io/>.
2. Click **Register a snap name** and register `svpp` (Public, Free).
3. In **Listing**, paste the Title, Summary, Description, Categories (`Development`), Icon (`apps/svpp-studio/assets/svpp-icon.svg`), and screenshots from `out/visual-e2e-graphite/{light_default,dark_default}.png`.
4. Generate a scoped CI upload token (on any Ubuntu machine or container with `snapcraft` installed):
   ```bash
   snapcraft export-login \
     --snaps=svpp \
     --acls=package_access,package_push,package_update,package_release \
     snapcraft.login
   ```
5. In GitHub → `mayurkubavat/svpp` → **Settings → Secrets and variables → Actions**, add repository secret `SNAPCRAFT_STORE_CREDENTIALS` with the contents of `snapcraft.login` (then delete `snapcraft.login` locally).
6. Run **Actions → Linux Snap Release (Ubuntu App Center)** (`workflow_dispatch`, channel `candidate` or `stable`), or push a `v*.*.*` git tag.

---

## 3. Linux Host Architecture Notes

- **Portal File Dialogs (`apps/svpp-studio/host/host_linux.cpp`):** Uses `GtkFileChooserNative` dispatched safely onto the GTK main loop, automatically routing through `xdg-desktop-portal` inside strict Snap & Flatpak sandboxes.
- **Asset Discovery (`apps/svpp-studio/host/main.cpp`, `studio_controller.cpp`, `apps/svpp/cli_cov_uvm.hpp`):** Resolves `/proc/self/exe` → `../share/svpp/dist` and `../share/svpp/uvm` (plus `SVPP_DIST_DIR` / `SVPP_SHARE_DIR` env overrides and `$SNAP_USER_COMMON/live-bridge` for the MCP mailbox).
- **Local Verification on Ubuntu 24.04:**
  ```bash
  snapcraft pack
  sudo snap install --dangerous ./svpp_1.5.0_*.snap
  svpp          # launches SV++ Studio desktop window
  svpp.cli --help
  ```
