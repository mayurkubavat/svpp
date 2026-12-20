#!/usr/bin/env python3
"""IEEE 1800-2023 §11 Expression & 4-State Differential Oracle for sv++.

Runs every SystemVerilog fixture under `tests/compliance/expr_4state/` through:
  1. `sv++ --backend scalar`
  2. `sv++ --backend parallel --threads 4` (asserts 100% scalar == parallel determinism)
  3. `iverilog -g2012` + `vvp` (primary IEEE 4-state reference oracle)
  4. `verilator --binary` (for 2-state fixtures tagged `// oracle: verilator`)
  5. `insim` (when present on PATH or standard local path, unless `--no-insim`)

With --svlang-cross-check, compare both compilers against five reviewed
positive and negative fixtures from the sibling svlang checkout.

Emits a crisp pass/fail summary table with unified diffs on any mismatch and exits
non-zero on any failure.
"""

from __future__ import annotations

import argparse
import difflib
import hashlib
import json
import os
import re
import shutil
import subprocess
import sys
import tempfile
import time
from pathlib import Path

if __package__:
    from . import ieee_verdict as verdict
else:
    import ieee_verdict as verdict


def normalize_transcript(text: str) -> str:
    lines = [ln.rstrip() for ln in text.splitlines()]
    return "\n".join(lines).strip()


def unified_diff_snippet(lhs_label: str, lhs: str, rhs_label: str, rhs: str, max_lines: int = 32) -> str:
    diff = list(
        difflib.unified_diff(
            lhs.splitlines(),
            rhs.splitlines(),
            fromfile=lhs_label,
            tofile=rhs_label,
            lineterm="",
            n=2,
        )
    )
    return "\n".join(diff[:max_lines])


def parse_directive_tags(src_text: str, prefix: str) -> dict[str, str]:
    """Parse `// <prefix>: <tool> (<reason>)` directives from fixture header."""
    tags: dict[str, str] = {}
    pat = re.compile(rf"^\s*//\s*{re.escape(prefix)}:\s*([a-zA-Z0-9_+-]+)(?:\s*\(([^)]*)\))?")
    for line in src_text.splitlines()[:10]:
        m = pat.match(line)
        if m:
            tool = m.group(1).lower()
            reason = (m.group(2) or f"tagged {prefix}").strip()
            tags[tool] = reason
    return tags


def find_default_insim() -> Path | None:
    which = shutil.which("insim")
    if which:
        return Path(which)
    candidates = [
        Path.home() / "Silicon" / "git" / "active" / "insim" / "target" / "release" / "insim",
        Path.home() / "Silicon" / "git" / "informal" / "target" / "release" / "insim",
    ]
    for cand in candidates:
        if cand.is_file() and os.access(cand, os.X_OK):
            return cand
    return None


def find_default_svpp(repo_root: Path) -> Path:
    candidates = [
        repo_root / "out" / "build" / "dev" / "apps" / "svpp" / "sv++",
        repo_root / "out" / "build" / "release" / "apps" / "svpp" / "sv++",
    ]
    for cand in candidates:
        if cand.exists():
            return cand
    return candidates[0]


def run_svpp(svpp_bin: Path, sv_file: Path, backend: str, threads: int | None) -> dict:
    cmd = [str(svpp_bin), str(sv_file), "--json", "--strict-time-limit", "--backend", backend]
    if threads is not None and backend == "parallel":
        cmd.extend(["--threads", str(threads)])
    t0 = time.monotonic()
    try:
        proc = subprocess.run(cmd, capture_output=True, text=True, timeout=30, check=False)
    except subprocess.TimeoutExpired:
        return {
            "returncode": -1,
            "elapsed_ms": round((time.monotonic() - t0) * 1000.0, 2),
            "stdout": "",
            "stderr": f"sv++ ({backend}) timed out after 30s",
        }
    elapsed_ms = round((time.monotonic() - t0) * 1000.0, 2)
    payload = verdict.read_payload(proc.stdout)
    problem = verdict.run_error(payload, backend)
    if not problem and not normalize_transcript(payload["stdout"]):
        problem = "missing expression output"
    payload["evidence_error"] = problem
    payload["returncode"] = proc.returncode
    payload["elapsed_ms"] = elapsed_ms
    if proc.stderr.strip():
        payload["stderr"] = proc.stderr.strip()
    return payload


def run_iverilog(
    iverilog_bin: Path, vvp_bin: Path, sv_file: Path, tmp_dir: Path
) -> tuple[str | None, str | None]:
    out_vvp = tmp_dir / f"{sv_file.stem}.vvp"
    comp = subprocess.run(
        [str(iverilog_bin), "-g2012", "-o", str(out_vvp), str(sv_file)],
        capture_output=True,
        text=True,
        timeout=30,
        check=False,
    )
    if comp.returncode != 0:
        return None, f"iverilog compile failed (rc={comp.returncode}): {(comp.stderr or comp.stdout).strip()[:400]}"
    sim = subprocess.run(
        [str(vvp_bin), str(out_vvp)],
        capture_output=True,
        text=True,
        timeout=30,
        check=False,
    )
    if sim.returncode != 0:
        return None, f"vvp failed (rc={sim.returncode}): {(sim.stderr or sim.stdout).strip()[:400]}"
    finish_re = re.compile(r"^.*:\d+: \$finish called at \d+")
    lines = [ln for ln in sim.stdout.splitlines() if not finish_re.match(ln)]
    return normalize_transcript("\n".join(lines)), None


def run_verilator(
    verilator_bin: Path, sv_file: Path, tmp_dir: Path
) -> tuple[str | None, str | None]:
    obj_dir = tmp_dir / f"vlt_{sv_file.stem}"
    comp = subprocess.run(
        [
            str(verilator_bin),
            "--binary",
            "--timing",
            "--no-assert",
            "-Wno-WIDTHEXPAND",
            "-Wno-WIDTHTRUNC",
            "-Wno-UNOPTFLAT",
            "-Wno-BLKSEQ",
            "-Wno-INITIALDLY",
            "-Wno-CASEINCOMPLETE",
            "-Wno-PROCASSINIT",
            "-Wno-UNSIGNED",
            "-Wno-CMPCONST",
            "-Mdir",
            str(obj_dir),
            "-o",
            "Vsim",
            str(sv_file),
        ],
        capture_output=True,
        text=True,
        timeout=60,
        check=False,
    )
    if comp.returncode != 0:
        return None, f"verilator compile failed (rc={comp.returncode}): {(comp.stderr or comp.stdout).strip()[:400]}"
    sim_bin = obj_dir / "Vsim"
    if not sim_bin.exists():
        return None, f"verilator binary missing at {sim_bin}"
    sim = subprocess.run(
        [str(sim_bin)],
        capture_output=True,
        text=True,
        timeout=30,
        check=False,
    )
    if sim.returncode != 0:
        return None, f"verilator sim failed (rc={sim.returncode}): {(sim.stderr or sim.stdout).strip()[:400]}"
    finish_re = re.compile(r"^- .*:\d+: Verilog \$finish$")
    lines = [
        ln
        for ln in sim.stdout.splitlines()
        if not finish_re.match(ln)
        and not ln.startswith("- S i m u l a t i o n")
        and not ln.startswith("- Verilator: ")
    ]
    return normalize_transcript("\n".join(lines)), None


def run_insim(insim_bin: Path, sv_file: Path) -> tuple[str | None, str | None]:
    try:
        proc = subprocess.run(
            [str(insim_bin), str(sv_file), "--no-cache"],
            capture_output=True,
            text=True,
            timeout=30,
            check=False,
        )
    except subprocess.TimeoutExpired:
        return None, "insim timed out after 30s"
    if proc.returncode != 0:
        detail = (proc.stderr or proc.stdout or "").strip()
        return None, f"insim exited with code {proc.returncode}: {detail[:400]}"
    lines = [
        ln
        for ln in proc.stdout.splitlines()
        if not ln.startswith("=== insim ")
        and not ln.startswith("git ")
        and not ln.startswith("Simulation finished at time ")
    ]
    return normalize_transcript("\n".join(lines)), None


# The two class-new errors are the return expression and the call argument.
# A different diagnostic or two equally wrong compilers do not satisfy the case.
SVLANG_CASES = {
    "conformance/ieee1800_2023/negative/class_new_expr_errors.sv": [(11, 16), (23, 20)],
    "conformance/ieee1800_2023/positive/packed_range_casts_and_pkg_nets.sv": [],
    "netlist/signed_context.sv": [],
    "netlist/signed_port.sv": [],
    "netlist/type_param_cast.sv": [],
}


def validate_compilers(candidate, reference, source: Path, expected: list[tuple[int, int]]) -> str:
    errors = verdict.compiler_errors(verdict.read_payload(candidate.stdout))
    if candidate.returncode != int(bool(expected)) or errors is None or len(errors) != len(expected):
        return "unexpected SV++ status or error count"
    for error, (line, column) in zip(errors, expected):
        loc = error.get("location")
        if (not isinstance(loc, dict) or Path(str(loc.get("file"))) != source
                or (loc.get("line"), loc.get("column")) != (line, column)
                or error["code"] != "E3099" or "'new' is only legal" not in error["message"]):
            return "wrong SV++ class-new diagnostic"
    log = reference.stdout + "\n" + reference.stderr
    summaries = re.findall(r"^(\d+) error\(s\), \d+ warning\(s\)$", log, re.M)
    diagnostics = [s for s in log.splitlines() if ": error:" in s]
    if (reference.returncode != int(bool(expected)) or summaries != [str(len(expected))]
            or len(diagnostics) != len(expected)):
        return "unexpected svlang status or error count"
    for diagnostic, (line, column) in zip(diagnostics, expected):
        if not diagnostic.startswith(f"{source}:{line}:{column}: error: 'new' is only legal"):
            return "wrong svlang class-new diagnostic"
    return ""


def run_svlang_cross_check(svpp_bin: Path, svlang_root: Path, svlang_bin: Path) -> dict:
    """Compare compile diagnostics, not expression type dumps or simulator output."""
    rows = []
    failures = []
    crashes = hangs = clean = diag_err = 0
    for name, expected in SVLANG_CASES.items():
        source = (svlang_root / "testdata" / name).resolve()
        row = {"file": name, "expected": expected}
        rows.append(row)
        try:
            row["sha256"] = hashlib.sha256(source.read_bytes()).hexdigest()
            candidate = subprocess.run([svpp_bin, "check", "--diag-format=json", source],
                                       capture_output=True, text=True, timeout=15, check=False)
            reference = subprocess.run([svlang_bin, "check", source],
                                       capture_output=True, text=True, timeout=15, check=False)
            row["svpp_rc"] = candidate.returncode
            row["svlang_rc"] = reference.returncode
            row["svpp_output"] = candidate.stdout + candidate.stderr
            row["svlang_output"] = reference.stdout + reference.stderr
            crashes += int(any(r.returncode < 0 or r.returncode >= 126 for r in (candidate, reference)))
            problem = validate_compilers(candidate, reference, source, expected)
        except subprocess.TimeoutExpired:
            hangs += 1
            problem = "timeout (>15s)"
        except OSError as error:
            problem = str(error)
        if problem:
            failures.append({"file": name, "reason": problem})
        elif expected:
            diag_err += 1
        else:
            clean += 1
    return {
        "enabled": True, "skipped": False, "svlang": str(svlang_bin),
        "checked": sum("svlang_rc" in row for row in rows),
        "clean": clean, "diag_err": diag_err, "crashes": crashes, "hangs": hangs,
        "ok": not failures and clean + diag_err == len(SVLANG_CASES) > 0,
        "failures": failures, "cases": rows,
    }


def main() -> int:
    repo_root = Path(__file__).resolve().parent.parent
    parser = argparse.ArgumentParser(
        description="IEEE 1800-2023 §11 Expression & 4-State Differential Oracle for sv++"
    )
    parser.add_argument(
        "--svpp",
        type=Path,
        default=find_default_svpp(repo_root),
        help="Path to sv++ binary",
    )
    parser.add_argument(
        "--fixtures-dir",
        type=Path,
        default=repo_root / "tests" / "compliance" / "expr_4state",
        help="Directory containing §11/4-state .sv fixtures",
    )
    parser.add_argument("--threads", type=int, default=4, help="Threads for --backend parallel")
    parser.add_argument(
        "--iverilog",
        type=Path,
        default=Path(shutil.which("iverilog")) if shutil.which("iverilog") else None,
    )
    parser.add_argument(
        "--vvp",
        type=Path,
        default=Path(shutil.which("vvp")) if shutil.which("vvp") else None,
    )
    parser.add_argument(
        "--verilator",
        type=Path,
        default=Path(shutil.which("verilator")) if shutil.which("verilator") else None,
    )
    parser.add_argument("--insim", type=Path, default=find_default_insim())
    parser.add_argument("--no-iverilog", action="store_true")
    parser.add_argument("--no-verilator", action="store_true")
    parser.add_argument("--no-insim", action="store_true")
    parser.add_argument(
        "--svlang-cross-check",
        action="store_true",
        help="Compare actual SV++ and svlang compiler decisions on reviewed expression fixtures",
    )
    parser.add_argument(
        "--svlang-root",
        type=Path,
        default=repo_root.parent / "svlang",
        help="Read-only svlang repository path",
    )
    parser.add_argument("--svlang-bin", type=Path, help="svlang executable for --svlang-cross-check")
    parser.add_argument("--json", action="store_true", help="Emit JSON report instead of ASCII table")
    args = parser.parse_args()

    if not args.svpp.exists():
        print(f"ERROR: sv++ binary not found at {args.svpp}", file=sys.stderr)
        return 2
    if not args.fixtures_dir.is_dir():
        print(f"ERROR: fixtures directory not found at {args.fixtures_dir}", file=sys.stderr)
        return 2

    fixtures = sorted(args.fixtures_dir.glob("*.sv"))
    if not fixtures:
        print(f"ERROR: no .sv fixtures found in {args.fixtures_dir}", file=sys.stderr)
        return 2

    use_iverilog = (
        not args.no_iverilog
        and args.iverilog is not None
        and args.vvp is not None
        and args.iverilog.exists()
        and args.vvp.exists()
    )
    use_verilator = (
        not args.no_verilator and args.verilator is not None and args.verilator.exists()
    )
    use_insim = not args.no_insim and args.insim is not None and args.insim.exists()

    results: list[dict] = []
    all_ok = True

    with tempfile.TemporaryDirectory(prefix="svpp_ieee_expr_oracle_") as tmp:
        tmp_dir = Path(tmp)
        for sv_file in fixtures:
            src_text = sv_file.read_text(encoding="utf-8")
            wants_verilator = "oracle: verilator" in src_text
            skips = parse_directive_tags(src_text, "oracle-skip")
            notes = parse_directive_tags(src_text, "oracle-note")

            scalar = run_svpp(args.svpp, sv_file, "scalar", None)
            parallel = run_svpp(args.svpp, sv_file, "parallel", args.threads)

            scalar_ok = scalar.get("returncode") == 0 and not scalar.get("evidence_error")
            parallel_ok = parallel.get("returncode") == 0 and not parallel.get("evidence_error")
            scalar_out = normalize_transcript(str(scalar.get("stdout", "")))
            parallel_out = normalize_transcript(str(parallel.get("stdout", "")))

            self_fail_lines = [ln for ln in scalar_out.splitlines()
                               if re.match(r"^\s*(?:FAIL|ERROR|FATAL)\b", ln, re.I)]
            det_ok = scalar_ok and parallel_ok and scalar_out == parallel_out and not self_fail_lines

            case_entry: dict = {
                "fixture": sv_file.name,
                "svpp_scalar_rc": scalar.get("returncode"),
                "svpp_parallel_rc": parallel.get("returncode"),
                "svpp_ms": scalar.get("elapsed_ms"),
                "determinism": "PASS" if det_ok else "FAIL",
                "self_fail_lines": self_fail_lines,
                "iverilog": "disabled",
                "verilator": "n/a (4-state)",
                "insim": "disabled",
                "diffs": [],
            }

            for mode, result, ok in (("scalar", scalar, scalar_ok), ("parallel", parallel, parallel_ok)):
                if not ok:
                    detail = result.get("stderr") or result.get("evidence_error") or result.get("stdout")
                    case_entry["diffs"].append(f"sv++ {mode} failed (rc={result['returncode']}): {detail}")
            if self_fail_lines:
                case_entry["diffs"].append(f"self-check failed: {self_fail_lines[0]}")
            elif scalar_ok and parallel_ok and not det_ok:
                case_entry["diffs"].append(
                    unified_diff_snippet("sv++(scalar)", scalar_out, "sv++(parallel)", parallel_out)
                )

            case_ok = det_ok

            # iverilog oracle
            if use_iverilog:
                if "iverilog" in skips:
                    case_entry["iverilog"] = f"SKIP ({skips['iverilog']})"
                else:
                    iv_out, iv_err = run_iverilog(args.iverilog, args.vvp, sv_file, tmp_dir)
                    if iv_err is not None:
                        case_entry["iverilog"] = "ERROR"
                        case_entry["diffs"].append(iv_err)
                        case_ok = False
                    elif scalar_ok and scalar_out == iv_out:
                        case_entry["iverilog"] = "MATCH"
                    else:
                        case_entry["iverilog"] = "MISMATCH"
                        case_entry["diffs"].append(
                            unified_diff_snippet("iverilog", iv_out or "", "sv++", scalar_out)
                        )
                        case_ok = False

            # verilator oracle (2-state fixtures tagged `// oracle: verilator`)
            if wants_verilator:
                if not use_verilator:
                    case_entry["verilator"] = "disabled"
                elif "verilator" in skips:
                    case_entry["verilator"] = f"SKIP ({skips['verilator']})"
                else:
                    vl_out, vl_err = run_verilator(args.verilator, sv_file, tmp_dir)
                    if vl_err is not None:
                        case_entry["verilator"] = "ERROR"
                        case_entry["diffs"].append(vl_err)
                        case_ok = False
                    elif scalar_ok and scalar_out == vl_out:
                        case_entry["verilator"] = "MATCH"
                    else:
                        case_entry["verilator"] = "MISMATCH"
                        case_entry["diffs"].append(
                            unified_diff_snippet("verilator", vl_out or "", "sv++", scalar_out)
                        )
                        case_ok = False

            # insim oracle (secondary differential cross-check)
            if use_insim:
                if "insim" in skips:
                    case_entry["insim"] = f"SKIP ({skips['insim']})"
                else:
                    in_out, in_err = run_insim(args.insim, sv_file)
                    if in_err is not None:
                        case_entry["insim"] = "ERR"
                        case_entry["diffs"].append(in_err)
                        case_ok = False
                    elif scalar_ok and scalar_out == in_out:
                        case_entry["insim"] = "MATCH"
                    else:
                        # An explanatory note cannot authorize a whole transcript.
                        case_entry["insim"] = "MISMATCH"
                        if "insim" in notes:
                            case_entry["diffs"].append(f"insim note: {notes['insim']}")
                        case_entry["diffs"].append(
                            unified_diff_snippet("insim", in_out or "", "sv++", scalar_out)
                        )
                        case_ok = False

            case_entry["pass"] = case_ok
            if not case_ok:
                all_ok = False
            results.append(case_entry)

    svlang_report = None
    if args.svlang_cross_check:
        svlang_bin = args.svlang_bin or Path(shutil.which("svlang") or args.svlang_root / "target/release/svlang")
        svlang_report = run_svlang_cross_check(args.svpp, args.svlang_root, svlang_bin)
        if svlang_report.get("ok") is not True:
            all_ok = False

    summary = {
        "schema": "svpp.ieee_expr_oracle/1",
        "svpp": str(args.svpp),
        "fixtures_total": len(results),
        "fixtures_passed": sum(1 for r in results if r["pass"]),
        "determinism_passed": sum(1 for r in results if r["determinism"] == "PASS"),
        "iverilog_matched": sum(1 for r in results if r["iverilog"] == "MATCH"),
        "iverilog_checked": sum(
            1 for r in results if r["iverilog"] in ("MATCH", "MISMATCH", "ERROR")
        ),
        "iverilog_skipped": sum(1 for r in results if r["iverilog"].startswith("SKIP")),
        "verilator_matched": sum(1 for r in results if r["verilator"] == "MATCH"),
        "verilator_checked": sum(
            1 for r in results if r["verilator"] in ("MATCH", "MISMATCH", "ERROR")
        ),
        "insim_matched": sum(1 for r in results if r["insim"] == "MATCH"),
        "insim_checked": sum(1 for r in results if r["insim"] in ("MATCH", "MISMATCH", "ERR")),
        "insim_known_diff": 0,  # retained for v1 consumers
        "insim_skipped": sum(1 for r in results if r["insim"].startswith("SKIP")),
        "all_ok": all_ok,
        "cases": results,
    }
    if svlang_report is not None:
        summary["svlang_cross_check"] = svlang_report

    if args.json:
        print(json.dumps(summary, indent=2))
        return 0 if all_ok else 1

    # Crisp ASCII diff table
    hdr = f"{'Fixture':<36} {'Det':<6} {'iverilog':<12} {'verilator':<14} {'insim':<12} {'Status'}"
    print(hdr)
    print("-" * len(hdr))
    for r in results:
        iv_col = "SKIP" if r["iverilog"].startswith("SKIP") else r["iverilog"]
        if r["insim"].startswith("SKIP"):
            in_col = "SKIP"
        else:
            in_col = r["insim"]
        st = "PASS" if r["pass"] else "FAIL"
        print(
            f"{r['fixture']:<36} {r['determinism']:<6} {iv_col:<12} {r['verilator']:<14} {in_col:<12} {st}"
        )
        if r["iverilog"].startswith("SKIP"):
            print(f"    note: iverilog {r['iverilog']}")
        if r["insim"].startswith("SKIP"):
            print(f"    note: insim {r['insim']}")
    print("-" * len(hdr))
    print(
        f"Summary: {summary['fixtures_passed']}/{summary['fixtures_total']} PASS | "
        f"det={summary['determinism_passed']}/{summary['fixtures_total']} | "
        f"iverilog={summary['iverilog_matched']}/{summary['iverilog_checked']} "
        f"(skip={summary['iverilog_skipped']}) | "
        f"verilator={summary['verilator_matched']}/{summary['verilator_checked']} | "
        f"insim={summary['insim_matched']}/{summary['insim_checked']} "
        f"(known_diff={summary['insim_known_diff']}, skip={summary['insim_skipped']})"
    )
    if svlang_report is not None:
        print(
            f"svlang cross-check: checked={svlang_report['checked']} "
            f"clean={svlang_report.get('clean', 0)} diag_err={svlang_report.get('diag_err', 0)} "
            f"crashes={svlang_report['crashes']} hangs={svlang_report['hangs']}"
        )

    for r in results:
        if r["diffs"]:
            print(f"\n=== DIFF: {r['fixture']} ===")
            for d in r["diffs"]:
                print(d)

    return 0 if all_ok else 1


if __name__ == "__main__":
    sys.exit(main())
