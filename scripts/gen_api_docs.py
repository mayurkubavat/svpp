#!/usr/bin/env python3
"""Generate sv++ v1 API documentation (docs/api/*.md) and optional v1 freeze lockfiles.

Zero external Python dependencies. Extracts:
  - Frozen v1 C++23 SDK (`libs/svpp_sdk/include/svpp/sdk.hpp`), C DPI/VPI headers, and
    internal library headers (`libs/*/include/**/*.hpp`) -> `docs/api/cpp-sdk-v1.md`
  - Live MCP 34-tool inventory from `svpp mcp` -> `docs/api/mcp-tools-v1.md`
    (and `schemas/mcp_tools.v1.lock.json` when `--update-lock` is passed)
  - Live CLI subcommands & flags from `svpp --help` -> `docs/api/cli-v1.md`
    (and `schemas/cli_contract.v1.lock.json` when `--update-lock` is passed)
  - Frozen JSON Schemas (`schemas/*.schema.json`) -> `docs/api/schemas-v1.md`
  - Top-level API Freeze Policy index -> `docs/api/README.md`
"""

from __future__ import annotations

import argparse
import json
import re
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
DOCS_DIR = ROOT / "docs" / "api"
SCHEMAS_DIR = ROOT / "schemas"

_TYPE_DECL_RE = re.compile(
    r"^(class|struct|enum\s+class|enum)\s+"
    r"(?:(?:alignas\s*\([^)]*\)|\[\[[^\]]+\]\])\s+)*"
    r"([A-Za-z_]\w*)\b"
)


def query_mcp_tools(svpp_bin: Path) -> list[dict]:
    """Query the live ``svpp mcp`` server via stdio JSON-RPC and return its tool list."""
    payload = (
        json.dumps(
            {
                "jsonrpc": "2.0",
                "id": 1,
                "method": "initialize",
                "params": {
                    "protocolVersion": "2024-11-05",
                    "capabilities": {},
                    "clientInfo": {"name": "svpp-docgen", "version": "1.0"},
                },
            }
        )
        + "\n"
        + json.dumps({"jsonrpc": "2.0", "id": 2, "method": "tools/list", "params": {}})
        + "\n"
    )
    proc = subprocess.run(
        [str(svpp_bin), "mcp"],
        input=payload,
        capture_output=True,
        text=True,
        cwd=str(ROOT),
        timeout=30,
        check=True,
    )
    for line in reversed(proc.stdout.splitlines()):
        line = line.strip()
        if not line:
            continue
        try:
            obj = json.loads(line)
        except json.JSONDecodeError:
            continue
        if isinstance(obj, dict) and obj.get("id") == 2 and "result" in obj:
            return obj["result"]["tools"]
    raise RuntimeError("Failed to read tools/list from `svpp mcp`")


def query_cli_help(svpp_bin: Path) -> str:
    """Invoke ``svpp --help`` and return its stdout text."""
    proc = subprocess.run(
        [str(svpp_bin), "--help"],
        capture_output=True,
        text=True,
        cwd=str(ROOT),
        timeout=30,
        check=True,
    )
    return proc.stdout


def parse_cli_contract(help_text: str) -> dict:
    """Parse frozen CLI subcommands, flags, and exit codes from ``sv++ --help`` output."""
    subcommands: list[str] = []
    options: list[str] = []
    for line in help_text.splitlines():
        m_sub = re.match(r"^\s+sv\+\+\s+([a-z][a-z0-9-]*)\b", line)
        if m_sub:
            name = m_sub.group(1)
            if name not in subcommands:
                subcommands.append(name)
        m_opt = re.match(r"^\s+(--?[A-Za-z][A-Za-z0-9_-]*)", line)
        if m_opt:
            flag = m_opt.group(1)
            if flag not in options:
                options.append(flag)
    return {
        "schema": "svpp.cli_contract/1",
        "frozen_version": "1.0",
        "exit_codes": {
            "0": "Success (pass / equivalent)",
            "1": "Compilation, elaboration, or lowering error",
            "2": "Runtime error ($fatal, $error, uncaught UVM_ERROR / UVM_FATAL)",
            "3": "Invalid CLI option or I/O error",
            "4": "Unsupported construct (e.g. CRV/coverage in --sim-only mode)",
            "5": "Strict --max-time limit reached before $finish",
        },
        "subcommands": subcommands,
        "options": options,
    }


def _strip_body_outside_parens(sig: str) -> str:
    """Strip an inline function body ``{...}`` outside parentheses and any trailing ``;``."""
    depth = 0
    for idx, ch in enumerate(sig):
        if ch == "(":
            depth += 1
        elif ch == ")" and depth > 0:
            depth -= 1
        elif ch == "{" and depth == 0:
            return sig[:idx].rstrip()
    return sig.rstrip(";").rstrip()


def _has_terminator_outside_parens(sig: str) -> bool:
    """Return True once parentheses balance and a ``;`` or top-level ``{`` is present."""
    depth = 0
    saw_open = False
    for ch in sig:
        if ch == "(":
            depth += 1
            saw_open = True
        elif ch == ")" and depth > 0:
            depth -= 1
        elif depth == 0 and saw_open and ch in (";", "{"):
            return True
    return False


def extract_cpp_declarations(header: Path) -> list[tuple[str, str]]:
    """Extract documented classes, structs, enums, and functions from a C/C++ header."""
    lines = header.read_text(encoding="utf-8").splitlines()
    results: list[tuple[str, str]] = []
    doc_buf: list[str] = []
    idx = 0
    total = len(lines)

    while idx < total:
        s = lines[idx].strip()
        if s.startswith("///"):
            doc_buf.append(s[3:].strip())
            idx += 1
            continue
        if not s:
            doc_buf.clear()
            idx += 1
            continue
        if s.startswith("//") or s.startswith("#"):
            idx += 1
            continue

        # Preserve doc_buf across single- or multi-line template headers.
        if re.match(r"^template\s*<", s):
            angle_depth = s.count("<") - s.count(">")
            idx += 1
            while angle_depth > 0 and idx < total:
                nxt = lines[idx].strip()
                angle_depth += nxt.count("<") - nxt.count(">")
                idx += 1
            continue

        m_type = _TYPE_DECL_RE.match(s)
        if m_type and not s.endswith(";"):
            sig = f"{m_type.group(1)} {m_type.group(2)}"
            results.append((sig, " ".join(doc_buf)))
            doc_buf.clear()
            idx += 1
            continue

        if doc_buf and "(" in s and not s.startswith(("if ", "for ", "while ", "return ")):
            parts = [s]
            look = idx + 1
            joined = s
            while not _has_terminator_outside_parens(joined) and look < min(total, idx + 8):
                nxt = lines[look].strip()
                if not nxt:
                    break
                parts.append(nxt)
                joined = " ".join(parts)
                look += 1
            sig = _strip_body_outside_parens(re.sub(r"\s+", " ", joined))
            results.append((sig, " ".join(doc_buf)))
            doc_buf.clear()
            idx = look
            continue

        doc_buf.clear()
        idx += 1
    return results


def render_readme(tools: list[dict], schemas: list[Path], cli_contract: dict) -> str:
    """Render the top-level ``docs/api/README.md`` API freeze index."""
    lines = [
        "# sv++ API Reference & v1 Freeze Policy",
        "",
        "<!-- Auto-generated by scripts/gen_api_docs.py — do not edit manually. -->",
        "",
        "This directory contains the generated API documentation and **v1 stability contracts** "
        "for `sv++`.",
        "",
        "## Stability Tiers",
        "",
        "| Surface | Status | Compatibility Guarantee | Reference |",
        "| :--- | :--- | :--- | :--- |",
        "| **C++23 Embedder SDK (`svpp::v1::Session`)** | **Frozen v1.0** | "
        "PIMPL-isolated (`libs/svpp_sdk/include/svpp/sdk.hpp`); additive-only within major v1; "
        "zero AST/IR/Kernel header leakage | [cpp-sdk-v1.md](cpp-sdk-v1.md) |",
        "| **IEEE 1800 DPI-C / VPI C Headers** | **Frozen v1.0** | "
        "Standard `svdpi.h` & `vpi_user.h` C ABI + `svpp_dpi_invoke_export*` | "
        "[cpp-sdk-v1.md](cpp-sdk-v1.md) |",
        f"| **JSON Wire Contracts (`svpp.*/1`)** | **Frozen v1.0** | "
        f"{len(schemas)} versioned JSON Schemas in `schemas/`; additive-only fields | "
        "[schemas-v1.md](schemas-v1.md) |",
        f"| **MCP Tool Surface (`sv++ mcp`)** | **Frozen v1.0** | "
        f"{len(tools)} locked tools in `schemas/mcp_tools.v1.lock.json`; no removals or breaking "
        "required params | [mcp-tools-v1.md](mcp-tools-v1.md) |",
        f"| **CLI Subcommands, Flags & Exit Codes** | **Frozen v1.0** | "
        f"{len(cli_contract['subcommands'])} subcommands & {len(cli_contract['options'])} flags "
        "locked in `schemas/cli_contract.v1.lock.json` | [cli-v1.md](cli-v1.md) |",
        "| **Internal C++ Libraries (`svlang/c++`, `svpp_ir`, `svpp_sim`, `svpp_ams`, ...)** | "
        "**Internal** | Evolving implementation modules behind `svpp::v1`; documented for "
        "contributors | [cpp-sdk-v1.md](cpp-sdk-v1.md#internal-c23-library-headers) |",
        "",
        "## Regenerating & Verifying",
        "",
        "```bash",
        "python3 scripts/gen_api_docs.py          # regenerate docs/api/*.md",
        "python3 scripts/verify_api_freeze.py     # enforce v1 compatibility & schema checks",
        "doxygen docs/api/Doxyfile                # build public C++23 API HTML/XML docs",
        "doxygen docs/api/Doxyfile.internals      # build full internal C++23 HTML/XML docs",
        "```",
        "",
    ]
    return "\n".join(lines)


def render_cpp_sdk_doc() -> str:
    """Render ``docs/api/cpp-sdk-v1.md`` from public SDK, C ABI, and library headers."""
    lines = [
        "# C++23 SDK (`svpp::v1`), DPI/VPI C ABI & Library Reference",
        "",
        "<!-- Auto-generated by scripts/gen_api_docs.py — do not edit manually. -->",
        "",
        "## Frozen v1 Public C++23 SDK (`libs/svpp_sdk/include/svpp/sdk.hpp`)",
        "",
        "Link against CMake target `svpp::sdk` (or install with `cmake --install`). "
        "Only standard C++23 headers are included by `svpp/sdk.hpp`.",
        "",
    ]
    sdk_hdr = ROOT / "libs/svpp_sdk/include/svpp/sdk.hpp"
    lines.append("| Symbol | Description |")
    lines.append("| :--- | :--- |")
    for sig, doc in extract_cpp_declarations(sdk_hdr):
        lines.append(f"| `{sig}` | {doc or '—'} |")
    lines.append("")

    lines.append("## Frozen IEEE 1800 C Interop Headers (`DPI-C` & `VPI`)")
    lines.append("")
    for rel in [
        "libs/svpp_dpi/include/svpp/dpi/svdpi.h",
        "libs/svpp_vpi/include/svpp/vpi/vpi_user.h",
    ]:
        p = ROOT / rel
        if not p.exists():
            continue
        lines.append(f"### `{rel}`")
        lines.append("")
        decls = extract_cpp_declarations(p)
        if decls:
            lines.append("| Symbol | Description |")
            lines.append("| :--- | :--- |")
            for sig, doc in decls:
                lines.append(f"| `{sig}` | {doc or '—'} |")
        else:
            lines.append("Standard IEEE 1800 C ABI header.")
        lines.append("")

    lines.append("## Internal C++23 Library Headers")
    lines.append("")
    lines.append(
        "Summary of the acyclic library DAG under `libs/` (contributor reference; not ABI-frozen):"
    )
    lines.append("")
    lines.append("| Library | Public Headers | Documented Declarations |")
    lines.append("| :--- | ---: | :--- |")
    for lib_dir in sorted((ROOT / "libs").iterdir()):
        if not lib_dir.is_dir() or lib_dir.name == "svpp_sdk":
            continue
        hdrs = (
            sorted((lib_dir / "include").rglob("*.hpp")) if (lib_dir / "include").exists() else []
        )
        top_syms: list[str] = []
        for h in hdrs:
            for sig, _ in extract_cpp_declarations(h):
                if sig.startswith(("class ", "struct ", "enum ")):
                    top_syms.append(f"`{sig.split()[-1]}`")
        preview = ", ".join(top_syms[:8]) + (" ..." if len(top_syms) > 8 else "")
        lines.append(f"| `{lib_dir.name}` | {len(hdrs)} | {preview or '—'} |")
    lines.append("")
    return "\n".join(lines)


def render_mcp_doc(tools: list[dict]) -> str:
    """Render ``docs/api/mcp-tools-v1.md`` from the live MCP tool definitions."""
    lines = [
        "# MCP Server Tool Reference (`sv++ mcp` — Frozen v1)",
        "",
        "<!-- Auto-generated by scripts/gen_api_docs.py — do not edit manually. -->",
        "",
        f"Total frozen tools: **{len(tools)}** (lockfile: `schemas/mcp_tools.v1.lock.json`).",
        "",
        "| # | Tool | Required Parameters | Description |",
        "| ---: | :--- | :--- | :--- |",
    ]
    for idx, tool in enumerate(tools, 1):
        schema = tool.get("inputSchema", {})
        req = ", ".join(f"`{r}`" for r in schema.get("required", [])) or "*(none)*"
        desc = (tool.get("description") or "").replace("\n", " ").replace("|", "\\|")
        lines.append(f"| {idx} | `{tool['name']}` | {req} | {desc} |")
    lines.append("")
    return "\n".join(lines)


def render_cli_doc(cli_contract: dict, help_text: str) -> str:
    """Render ``docs/api/cli-v1.md`` from the parsed CLI contract and help output."""
    lines = [
        "# CLI Reference & Exit Code Contract (`sv++` — Frozen v1)",
        "",
        "<!-- Auto-generated by scripts/gen_api_docs.py — do not edit manually. -->",
        "",
        "Lockfile: `schemas/cli_contract.v1.lock.json`.",
        "",
        "## Exit Codes",
        "",
        "| Code | Meaning |",
        "| ---: | :--- |",
    ]
    for code, meaning in cli_contract["exit_codes"].items():
        lines.append(f"| `{code}` | {meaning} |")
    lines.extend(
        [
            "",
            "## Frozen Subcommands",
            "",
            ", ".join(f"`{s}`" for s in cli_contract["subcommands"]),
            "",
            "## Full `sv++ --help` Output",
            "",
            "```text",
            help_text.rstrip(),
            "```",
            "",
        ]
    )
    return "\n".join(lines)


def render_schemas_doc(schemas: list[Path]) -> str:
    """Render ``docs/api/schemas-v1.md`` from frozen JSON Schema files."""
    lines = [
        "# Frozen JSON Wire Schemas (`svpp.*/1`)",
        "",
        "<!-- Auto-generated by scripts/gen_api_docs.py — do not edit manually. -->",
        "",
        "| Schema | File | Required Keys | Description |",
        "| :--- | :--- | :--- | :--- |",
    ]
    for sp in schemas:
        data = json.loads(sp.read_text(encoding="utf-8"))
        title = data.get("title", sp.name)
        req = ", ".join(f"`{k}`" for k in data.get("required", []))
        desc = (data.get("description") or "").replace("|", "\\|")
        lines.append(f"| `{title}` | `schemas/{sp.name}` | {req} | {desc} |")
    lines.append("")
    return "\n".join(lines)


def main() -> int:
    """CLI entry point for generating or checking ``docs/api/*.md``."""
    ap = argparse.ArgumentParser(description="Generate sv++ v1 API docs and freeze lockfiles")
    ap.add_argument("--bin", default=str(ROOT / "out/build/release/apps/svpp/svpp"))
    ap.add_argument(
        "--update-lock",
        action="store_true",
        help="Write/update v1 lockfiles under schemas/",
    )
    ap.add_argument(
        "--check",
        action="store_true",
        help="Verify docs/api/*.md are up to date without writing",
    )
    args = ap.parse_args()

    svpp_bin = Path(args.bin)
    if not svpp_bin.exists():
        print(f"error: svpp binary not found at {svpp_bin}", file=sys.stderr)
        return 2

    tools = query_mcp_tools(svpp_bin)
    help_text = query_cli_help(svpp_bin)
    cli_contract = parse_cli_contract(help_text)
    schemas = sorted(SCHEMAS_DIR.glob("*.schema.json"))

    if args.update_lock:
        SCHEMAS_DIR.mkdir(parents=True, exist_ok=True)
        mcp_lock = {
            "schema": "svpp.mcp_tools_lock/1",
            "frozen_version": "1.0",
            "tool_count": len(tools),
            "tools": [
                {
                    "name": t["name"],
                    "required": sorted(t.get("inputSchema", {}).get("required", [])),
                    "properties": {
                        k: v.get("type", "any")
                        for k, v in sorted(t.get("inputSchema", {}).get("properties", {}).items())
                    },
                }
                for t in tools
            ],
        }
        (SCHEMAS_DIR / "mcp_tools.v1.lock.json").write_text(
            json.dumps(mcp_lock, indent=2) + "\n", encoding="utf-8"
        )
        (SCHEMAS_DIR / "cli_contract.v1.lock.json").write_text(
            json.dumps(cli_contract, indent=2) + "\n", encoding="utf-8"
        )
        print(f"Updated lockfiles in {SCHEMAS_DIR}")

    outputs = {
        DOCS_DIR / "README.md": render_readme(tools, schemas, cli_contract),
        DOCS_DIR / "cpp-sdk-v1.md": render_cpp_sdk_doc(),
        DOCS_DIR / "mcp-tools-v1.md": render_mcp_doc(tools),
        DOCS_DIR / "cli-v1.md": render_cli_doc(cli_contract, help_text),
        DOCS_DIR / "schemas-v1.md": render_schemas_doc(schemas),
    }

    if args.check:
        stale = []
        for path, expected in outputs.items():
            if not path.exists() or path.read_text(encoding="utf-8") != expected:
                stale.append(str(path.relative_to(ROOT)))
        if stale:
            print(f"error: stale generated API docs: {', '.join(stale)}", file=sys.stderr)
            print("Run `python3 scripts/gen_api_docs.py` to refresh.", file=sys.stderr)
            return 1
        print(f"OK: {len(outputs)} generated API docs in docs/api/ are up to date.")
        return 0

    DOCS_DIR.mkdir(parents=True, exist_ok=True)
    for path, content in outputs.items():
        path.write_text(content, encoding="utf-8")
        print(f"Wrote {path.relative_to(ROOT)}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
