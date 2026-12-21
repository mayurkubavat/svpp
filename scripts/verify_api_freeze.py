#!/usr/bin/env python3
"""Verify sv++ v1 API Freeze invariants.

Checks:
  1. C++23 SDK Header Isolation (`libs/svpp_sdk/include/svpp/sdk.hpp`):
     - `kApiVersionMajor = 1u;`
     - Zero internal `#include "svpp/..."` leakage
  2. MCP Tool Surface Backward Compatibility (`schemas/mcp_tools.v1.lock.json`):
     - Every locked tool still exists in live `svpp mcp`
     - No locked parameter property removed or type-changed
     - No new required parameters added to existing locked tools
  3. CLI Surface Backward Compatibility (`schemas/cli_contract.v1.lock.json`):
     - Every locked subcommand and option still exists in `svpp --help`
  4. Live JSON Schema Contract Validation (`schemas/*.schema.json`):
     - Validates real `svpp --json`, `--stats-json`, `check --diag-format=json`,
       `diff-traces`, and `examples/upf_soc_power_domains/soc_lp.svppw`
  5. Generated API Documentation Freshness (`docs/api/*.md`)
"""

from __future__ import annotations

import argparse
import json
import re
import subprocess
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
SCHEMAS_DIR = ROOT / "schemas"


def check_json_against_schema(obj: dict, schema: dict, label: str) -> list[str]:
    """Validate a JSON object against required keys, const/enum rules, and types."""
    errs: list[str] = []
    if not isinstance(obj, dict):
        return [f"{label}: expected JSON object, got {type(obj).__name__}"]
    for req in schema.get("required", []):
        if req not in obj:
            errs.append(f"{label}: missing required field '{req}'")
    props = schema.get("properties", {})
    for k, rule in props.items():
        if k not in obj:
            continue
        val = obj[k]
        if "const" in rule and val != rule["const"]:
            errs.append(f"{label}.{k}: expected const {rule['const']!r}, got {val!r}")
        if "enum" in rule and val not in rule["enum"]:
            errs.append(f"{label}.{k}: value {val!r} not in enum {rule['enum']!r}")
        expected_t = rule.get("type")
        if expected_t is not None:
            types = expected_t if isinstance(expected_t, list) else [expected_t]
            ok_type = False
            for t in types:
                if t == "null" and val is None:
                    ok_type = True
                elif t == "boolean" and isinstance(val, bool):
                    ok_type = True
                elif t == "integer" and isinstance(val, int) and not isinstance(val, bool):
                    ok_type = True
                elif (
                    t == "number"
                    and isinstance(val, (int, float))
                    and not isinstance(val, bool)
                ):
                    ok_type = True
                elif t == "string" and isinstance(val, str):
                    ok_type = True
                elif t == "array" and isinstance(val, list):
                    ok_type = True
                elif t == "object" and isinstance(val, dict):
                    ok_type = True
            if not ok_type:
                errs.append(f"{label}.{k}: expected type {types}, got {type(val).__name__}")
    return errs


def _report_step(label: str, errors: list[str], before_count: int) -> None:
    """Print ``[PASS]`` if no errors were added since ``before_count``, else ``[FAIL]``."""
    tag = "PASS" if len(errors) == before_count else "FAIL"
    print(f"[{tag}] {label}")


def main() -> int:
    """Run all five v1 API freeze checks and return 0 on full pass."""
    ap = argparse.ArgumentParser(description="Verify sv++ v1 frozen API compatibility")
    ap.add_argument("--bin", default=str(ROOT / "out/build/release/apps/svpp/svpp"))
    args = ap.parse_args()
    svpp_bin = Path(args.bin)
    if not svpp_bin.exists():
        print(f"error: svpp binary not found at {svpp_bin}", file=sys.stderr)
        return 2

    errors: list[str] = []

    # 1. C++23 SDK Header Isolation & Version Freeze
    before = len(errors)
    sdk_hdr = (ROOT / "libs/svpp_sdk/include/svpp/sdk.hpp").read_text(encoding="utf-8")
    if "kApiVersionMajor = 1u;" not in sdk_hdr:
        errors.append("sdk.hpp: kApiVersionMajor must remain 1u for v1 freeze")
    leaked = re.findall(r'#include\s+"svpp/[^"]+"', sdk_hdr)
    if leaked:
        errors.append(f"sdk.hpp: internal header leakage detected: {leaked}")
    _report_step("1. C++23 SDK facade isolation & v1 version constant", errors, before)

    # Import helpers from gen_api_docs.py
    sys.path.insert(0, str(ROOT / "scripts"))
    import gen_api_docs  # noqa: E402

    # 2. MCP Tool Surface Backward Compatibility
    before = len(errors)
    mcp_lock = json.loads((SCHEMAS_DIR / "mcp_tools.v1.lock.json").read_text(encoding="utf-8"))
    live_tools = {t["name"]: t for t in gen_api_docs.query_mcp_tools(svpp_bin)}
    for locked in mcp_lock["tools"]:
        name = locked["name"]
        if name not in live_tools:
            errors.append(f"MCP breaking change: frozen tool '{name}' was removed")
            continue
        live_schema = live_tools[name].get("inputSchema", {})
        live_props = live_schema.get("properties", {})
        live_req = set(live_schema.get("required", []))
        locked_req = set(locked.get("required", []))
        new_req = live_req - locked_req
        if new_req:
            errors.append(
                f"MCP breaking change: tool '{name}' added required params {sorted(new_req)}"
            )
        for pname, ptype in locked.get("properties", {}).items():
            if pname not in live_props:
                errors.append(f"MCP breaking change: tool '{name}' removed param '{pname}'")
            elif live_props[pname].get("type", "any") != ptype:
                errors.append(
                    f"MCP breaking change: tool '{name}.{pname}' changed type "
                    f"{ptype!r} -> {live_props[pname].get('type', 'any')!r}"
                )
    _report_step(
        f"2. MCP v1 freeze verified ({len(mcp_lock['tools'])} locked tools, "
        f"{len(live_tools)} live)",
        errors,
        before,
    )

    # 3. CLI Subcommands & Options Backward Compatibility
    before = len(errors)
    cli_lock = json.loads((SCHEMAS_DIR / "cli_contract.v1.lock.json").read_text(encoding="utf-8"))
    live_cli = gen_api_docs.parse_cli_contract(gen_api_docs.query_cli_help(svpp_bin))
    for sub in cli_lock["subcommands"]:
        if sub not in live_cli["subcommands"]:
            errors.append(f"CLI breaking change: frozen subcommand '{sub}' missing from --help")
    for opt in cli_lock["options"]:
        if opt not in live_cli["options"]:
            errors.append(f"CLI breaking change: frozen option '{opt}' missing from --help")
    _report_step(
        f"3. CLI v1 freeze verified ({len(cli_lock['subcommands'])} subcommands, "
        f"{len(cli_lock['options'])} options)",
        errors,
        before,
    )

    # 4. Live JSON Schema Validation against real outputs
    before = len(errors)
    with tempfile.TemporaryDirectory(prefix="svpp_freeze_") as td:
        tmp = Path(td)
        sv_file = tmp / "smoke.sv"
        sv_file.write_text(
            'module top; logic a = 0; initial begin #5 a = 1; $display("OK"); '
            "$finish; end endmodule\n",
            encoding="utf-8",
        )
        vcd_file = tmp / "smoke.vcd"

        # svpp.run/1
        p_run = subprocess.run(
            [str(svpp_bin), "--json", "--vcd", str(vcd_file), str(sv_file)],
            capture_output=True,
            text=True,
            cwd=str(ROOT),
            check=True,
        )
        run_obj = json.loads(p_run.stdout.strip().splitlines()[-1])
        run_schema = json.loads(
            (SCHEMAS_DIR / "svpp.run.v1.schema.json").read_text(encoding="utf-8")
        )
        errors.extend(check_json_against_schema(run_obj, run_schema, "svpp.run/1"))

        # svpp.stats/1
        p_stats = subprocess.run(
            [str(svpp_bin), "--stats-json", str(sv_file)],
            capture_output=True,
            text=True,
            cwd=str(ROOT),
            check=True,
        )
        stats_obj = json.loads(p_stats.stdout.strip().splitlines()[-1])
        stats_schema = json.loads(
            (SCHEMAS_DIR / "svpp.stats.v1.schema.json").read_text(encoding="utf-8")
        )
        errors.extend(check_json_against_schema(stats_obj, stats_schema, "svpp.stats/1"))

        # svpp.diagnostics/1
        p_diag = subprocess.run(
            [str(svpp_bin), "check", "--diag-format=json", str(sv_file)],
            capture_output=True,
            text=True,
            cwd=str(ROOT),
            check=True,
        )
        diag_obj = json.loads(p_diag.stdout.strip())
        diag_schema = json.loads(
            (SCHEMAS_DIR / "svpp.diagnostics.v1.schema.json").read_text(encoding="utf-8")
        )
        errors.extend(check_json_against_schema(diag_obj, diag_schema, "svpp.diagnostics/1"))

        # svpp.evidence/1
        p_ev = subprocess.run(
            [str(svpp_bin), "diff-traces", str(vcd_file), str(vcd_file)],
            capture_output=True,
            text=True,
            cwd=str(ROOT),
            check=True,
        )
        ev_obj = json.loads(p_ev.stdout.strip())
        ev_schema = json.loads(
            (SCHEMAS_DIR / "svpp.evidence.v1.schema.json").read_text(encoding="utf-8")
        )
        errors.extend(check_json_against_schema(ev_obj, ev_schema, "svpp.evidence/1"))

        # svpp.wave_layout/1 (real curated .svppw)
        layout_obj = json.loads(
            (ROOT / "examples/upf_soc_power_domains/soc_lp.svppw").read_text(encoding="utf-8")
        )
        layout_schema = json.loads(
            (SCHEMAS_DIR / "svpp.wave_layout.v1.schema.json").read_text(encoding="utf-8")
        )
        errors.extend(check_json_against_schema(layout_obj, layout_schema, "svpp.wave_layout/1"))

    _report_step(
        "4. Live JSON outputs validated against frozen schemas/*.schema.json", errors, before
    )

    # 5. Generated API docs freshness
    before = len(errors)
    p_docs = subprocess.run(
        [sys.executable, str(ROOT / "scripts/gen_api_docs.py"), "--bin", str(svpp_bin), "--check"],
        capture_output=True,
        text=True,
        cwd=str(ROOT),
    )
    if p_docs.returncode != 0:
        errors.append(p_docs.stderr.strip() or "docs/api/*.md are out of date")
    _report_step("5. Generated API documentation (docs/api/*.md) is fresh", errors, before)

    if errors:
        print("\nAPI FREEZE VERIFICATION FAILED:", file=sys.stderr)
        for err in errors:
            print(f"  - {err}", file=sys.stderr)
        return 1

    print("\nAPI Freeze Verification Summary: ALL 5 CHECKS PASSED")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
