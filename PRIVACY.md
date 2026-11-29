# Privacy Policy — SV++ (`com.mayurkubavat.svpp`)

**Effective Date:** November 29, 2026  
**Developer:** Mayur Kubavat  
**App Name:** SV++ (SV++ Studio)  
**Bundle Identifier:** `com.mayurkubavat.svpp`  
**App Store Privacy Summary:** **Data Not Collected**

---

## 1. Summary: Data Not Collected

**SV++ does not collect, store, transmit, sell, or share any personal data, usage analytics, crash telemetry, or user design files.**

In Apple App Store Connect privacy terms, SV++ falls strictly under **Data Not Collected** across all data categories (Contact Info, Health & Fitness, Financial Info, Location, Sensitive Info, Contacts, User Content, Browsing History, Search History, Identifiers, Purchases, Usage Data, Diagnostics, and Other Data).

---

## 2. 100% On-Device Simulation & Processing

All SystemVerilog (IEEE 1800-2023), UVM 1.2, SystemVerilog Assertions (SVA), Constrained Random Verification (CRV), Functional & RTL Code Coverage (UCIS), UPF 3.1 low-power analysis, SystemC co-simulation, and waveform rendering execute **100% locally on your Mac**.

Your RTL source files, testbenches, waveforms (`.vcd`, `.fst`), layout files (`.svppw`), and coverage reports never leave your device.

---

## 3. Local Loopback Architecture (`127.0.0.1` Only)

SV++ uses a native macOS host binary paired with an embedded `WKWebView` workbench UI:

- **Internal Loopback Bridge (`127.0.0.1`):** The native C++23 simulation engine communicates with the embedded `WKWebView` solely over the macOS local loopback interface (`127.0.0.1`, default port `7474` with automatic ephemeral loopback port fallback). The server **never** binds to external network interfaces (`0.0.0.0`) and does not accept remote connections.
- **Optional Local AI Copilot (`127.0.0.1:11434`):** Users may optionally connect SV++'s AI Copilot panel to a locally installed and user-operated Ollama server running on `127.0.0.1:11434`. This integration is strictly user-initiated, strictly restricted to loopback (`127.0.0.1`), and does not contact any cloud API or third-party AI service. When Ollama is not installed or not running, SV++ operates normally 100% offline.

---

## 4. macOS App Sandbox & User-Selected File Access

The Mac App Store edition of SV++ runs inside Apple's **macOS App Sandbox** (`com.apple.security.app-sandbox`):

- SV++ accesses files and project folders **only** when explicitly selected by you through standard macOS Open/Save dialogs (`NSOpenPanel` / `NSSavePanel`), Finder "Open With", or drag-and-drop, using Apple's security-scoped resource permissions (`com.apple.security.files.user-selected.read-write`).
- SV++ does not scan your home directory, Documents, Desktop, or iCloud Drive without your explicit selection.
- Local UI preferences (such as selected color theme and dock layout) are stored solely inside the app's private macOS sandbox container on your device.

---

## 5. Zero Telemetry, Zero Accounts, Zero Third-Party SDKs

- **No Accounts or Sign-In:** SV++ requires no registration, login, license server, or internet connection.
- **No Analytics or Tracking:** SV++ contains zero third-party analytics, advertising, attribution, or telemetry SDKs.
- **No Remote Crash Reporting:** SV++ does not upload crash logs or diagnostics to the developer. (Standard macOS crash diagnostics, if enabled by you in macOS System Settings, are governed solely by Apple's privacy policy.)

---

## 6. Children's Privacy

Because SV++ collects no data of any kind from any user, it does not knowingly collect personal information from children under 13 (or the applicable age of digital consent in your jurisdiction).

---

## 7. Changes to This Policy

If a future version of SV++ ever introduces optional features that handle data differently, this Privacy Policy will be updated before release and reflected accurately in the App Store Privacy Nutrition Label.

---

## 8. Contact & Support

If you have questions about this Privacy Policy or SV++'s privacy practices, please open an issue or contact the developer via the project support page:

- **Support & Issues:** <https://github.com/mayurkubavat/svpp/issues>
- **Privacy Policy URL:** <https://github.com/mayurkubavat/svpp/blob/main/PRIVACY.md>
