# SV++ Documentation

Welcome to the documentation portal for **`sv++` (`svpp` v1.12.0)** — a C++23 simulator and native desktop verification workbench for IEEE 1800-2023 SystemVerilog, UVM 1.2 & UVM 2020, IEEE 1666 SystemC 3.0 / TLM-2.0, IEEE 1666.1 SystemC-AMS, and IEEE 1801 UPF 3.1.

## Documentation Map

| Section | Entry Point | Contents |
| :--- | :--- | :--- |
| **System Architecture** | [Architecture Overview](architecture.md) | 16-library C++23 acyclic DAG, `svlang/c++` frontend boundary, zero-HTTP core, MAS sandbox, CLI & native workbench |
| **Engine Internals** | [00 — Base & Memory Layout](internals/00-base-and-memory-layout.md) | Layer-by-layer technical walkthroughs covering `svpp_base`, `svlang/c++` lowering, IR & kernel, HVL/UVM runtime, WaveDb/MCP/AI, co-simulation, and workbench host |
| **Frozen v1 API Reference** | [API Freeze & Index](api/README.md) | Frozen `svpp::v1` C++23 SDK, DPI-C & VPI C headers, 34 MCP tools, CLI contract, and 7 JSON schemas |
| **IEEE 1800 Conformance** | [Clause-by-Clause Scoreboard](compliance/IEEE_1800_SCOREBOARD.md) | Automated IEEE 1800-2023 chapter pass rates, simulation marker verification, and negative-test auditing |
| **Workbench Verification** | [5-Layer UI Testing Methodology](testing/UI_TESTING_METHODOLOGY.md) | Vitest unit contracts, real-pointer CDP hit-testing, canvas timescale probes, PNG visual regression, and native `WKWebView` smoke protocol |
| **Release & Packaging** | [Release Playbook](release-playbook.md) | macOS App Store & Direct DMG, Ubuntu App Center Snap, Windows MSIX, and screenshot/versioning checklist |
| **Visual Identity** | [Silicon Suite Branding](branding/README.md) | Unified D3 Die Keyline icons and SVG regeneration commands |

## Quick Verification Commands

```bash
./scripts/gate.sh                                         # 6-stage C++23 build, tidy, DAG & sanitizer gate
python3 scripts/verify_api_freeze.py                      # v1 SDK, MCP (34 tools), CLI & schema compatibility
python3 scripts/check_docs.py --strict                    # links, Zensical nav, policy, Ruff, TS & portal build
```
