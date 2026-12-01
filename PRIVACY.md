# Privacy Policy — SV++ (`com.mayurkubavat.svpp`)

**Effective Date:** November 29, 2026  
**Developer:** Mayur Kubavat  
**App Name:** SV++  
**Bundle Identifier:** `com.mayurkubavat.svpp`  
**App Store Privacy Summary:** **Data Not Collected**

---

## 1. Summary: Data Not Collected

**SV++ does not collect, store, transmit, sell, or share any personal data, usage analytics, crash telemetry, or user design files.**

In Apple App Store Connect privacy terms, SV++ falls under **Data Not Collected** across all data categories (Contact Info, Health & Fitness, Financial Info, Location, Sensitive Info, Contacts, User Content, Browsing History, Search History, Identifiers, Purchases, Usage Data, Diagnostics, and Other Data).

---

## 2. Local On-Device Execution

SystemVerilog (IEEE 1800-2023), Accellera UVM 1.2, SystemVerilog Assertions (SVA), RTL Code Coverage (Line/Branch/Toggle/FSM + UCIS XML export), and waveform rendering execute locally on your machine. (Direct CLI/desktop editions additionally support optional local CRV, functional coverage, UPF 3.1, and SystemC adapters.)

Your RTL source files, testbenches, waveforms (`.vcd`, `.fst`), layout files (`.svppw`, `.gtkw`, `.svpp-session`), and coverage reports stay on your device.

---

## 3. Local Architecture (Zero Cloud Dependencies)

SV++ pairs a native C++23 host binary with an embedded webview workbench (`WKWebView` on macOS, `WebKitGTK` on Linux):

- **Mac App Store In-Process Bridge (Zero Listening Sockets):** The Mac App Store edition runs inside Apple's App Sandbox with **no `com.apple.security.network.server` entitlement** and opens **zero listening network ports**. All UI assets, simulation RPCs, and live waveform/state updates flow strictly in-process via `WKURLSchemeHandler` (`svpp://app/`) and `WKScriptMessageHandlerWithReply`.
- **Direct / Linux Loopback Bridge (`127.0.0.1` Only):** The non-sandboxed Direct macOS and Linux Snap editions communicate over the local loopback interface (`127.0.0.1`, default port `7474` with automatic ephemeral fallback) so local CLI/MCP automation can interact with the workbench. They never bind to external interfaces (`0.0.0.0`) and never accept remote connections.
- **Optional Local `svAgent` (`127.0.0.1:11434`):** The right-pane `svAgent` window is off by default and initiates **zero network connections at startup**. Users who toggle it on may optionally connect to a locally installed Ollama server at `127.0.0.1:11434`. Connections are strictly user-initiated, restricted to loopback (`127.0.0.1`), and never contact cloud APIs. Without Ollama running, SV++ runs 100% offline with zero network activity.

---

## 4. Sandboxed File Access

The Mac App Store edition runs inside Apple's **macOS App Sandbox** (`com.apple.security.app-sandbox`), and the Ubuntu App Center edition runs under Snap **strict confinement**:

- SV++ accesses files and project folders only when you select them through standard system Open/Save dialogs (`NSOpenPanel` / `NSSavePanel` on macOS, `GtkFileChooserNative` / `xdg-desktop-portal` on Linux), Finder "Open With", or drag-and-drop.
- SV++ does not scan your home directory, Documents, Desktop, or cloud storage without explicit selection.
- UI preferences (theme selection and dock layout) are stored only inside the app's local sandbox storage.

---

## 5. No Telemetry, Accounts, or Third-Party SDKs

- **No Accounts or Sign-In:** SV++ requires no registration, login, license server, or internet access.
- **No Analytics or Tracking:** SV++ contains no third-party analytics, advertising, attribution, or telemetry SDKs.
- **No Remote Crash Reporting:** SV++ does not upload crash logs or diagnostics. OS-level crash reporting, if enabled by you in system settings, is governed solely by your OS vendor's privacy policy.

---

## 6. Children's Privacy

Because SV++ collects no data from any user, it does not collect personal information from children under 13 (or the applicable age of digital consent in your jurisdiction).

---

## 7. Changes to This Policy

If a future release introduces optional features that handle data differently, this Privacy Policy will be updated before release and reflected in the App Store Privacy Nutrition Label.

---

## 8. Contact & Support

If you have questions about this Privacy Policy, open an issue on the project support page:

- **Support & Issues:** <https://github.com/mayurkubavat/svpp/issues>
- **Privacy Policy URL:** <https://github.com/mayurkubavat/svpp/blob/main/PRIVACY.md>
