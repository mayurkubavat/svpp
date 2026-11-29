#!/usr/bin/env python3
"""Curated Real-RTL Differential Oracle & Read-Only Open-Source Corpus Smoke Harness for sv++.

Runs every SystemVerilog fixture under `tests/fixtures/rtl/` through:
  1. `sv++ --backend scalar` and `sv++ --backend parallel` (checking bit-exact determinism)
  2. `iverilog -g2012` / `vvp` (4-state IEEE 1800 reference)
  3. `verilator --binary` (2-state compiled reference; skipped on fixtures tagged `diff-oracle: 4state`)
  4. `insim` (4-state IEEE 1800 reference, when present)

Optionally (`--svlang-corpus-smoke`), runs a read-only `sv++ check --diag-format=json` smoke pass
over a curated list of real open-source RTL files from `/Users/mkubavat/Silicon/git/svlang/references/corpus/`
(common_cells, ibex) confirming zero crashes/hangs and valid `svpp.diagnostics/1` JSON output.
"""

from __future__ import annotations

import argparse
import difflib
import json
import os
import re
import shutil
import subprocess
import sys
import tempfile
import time
from pathlib import Path

CURATED_CORPUS_FILES: list[tuple[str, list[str]]] = [
    # common_cells leaf & mid-level RTL modules (with common_cells/include)
    ("common_cells/src/cc_binary_to_gray.sv", ["common_cells/include"]),
    ("common_cells/src/cc_gray_to_binary.sv", ["common_cells/include"]),
    ("common_cells/src/cc_counter.sv", ["common_cells/include"]),
    ("common_cells/src/cc_delta_counter.sv", ["common_cells/include"]),
    ("common_cells/src/cc_edge_detect.sv", ["common_cells/include"]),
    ("common_cells/src/cc_edge_propagator_tx.sv", ["common_cells/include"]),
    ("common_cells/src/cc_fifo_v3.sv", ["common_cells/include"]),
    ("common_cells/src/cc_cdc_fifo_gray.sv", ["common_cells/include"]),
    ("common_cells/src/cc_rr_arb_tree.sv", ["common_cells/include"]),
    ("common_cells/src/cc_stream_register.sv", ["common_cells/include"]),
    ("common_cells/src/cc_stream_demux.sv", ["common_cells/include"]),
    ("common_cells/src/cc_stream_filter.sv", ["common_cells/include"]),
    ("common_cells/src/cc_stream_mux.sv", ["common_cells/include"]),
    ("common_cells/src/cc_passthrough_stream_fifo.sv", ["common_cells/include"]),
    ("common_cells/src/cc_lossy_valid_to_stream.sv", ["common_cells/include"]),
    ("common_cells/src/cc_ecc_encode.sv", ["common_cells/include"]),
    ("common_cells/src/cc_ecc_decode.sv", ["common_cells/include"]),
    ("common_cells/src/cc_lzc.sv", ["common_cells/include"]),
    ("common_cells/src/cc_popcount.sv", ["common_cells/include"]),
    ("common_cells/src/cc_unread.sv", ["common_cells/include"]),
    # ibex RTL modules
    ("ibex/rtl/ibex_pkg.sv", ["ibex/rtl"]),
    ("ibex/rtl/ibex_csr.sv", ["ibex/rtl"]),
    ("ibex/rtl/ibex_counter.sv", ["ibex/rtl"]),
    ("ibex/rtl/ibex_alu.sv", ["ibex/rtl"]),
    ("ibex/rtl/ibex_branch_predict.sv", ["ibex/rtl"]),
    ("ibex/rtl/ibex_compressed_decoder.sv", ["ibex/rtl"]),
    ("ibex/rtl/ibex_decoder.sv", ["ibex/rtl"]),
    ("ibex/rtl/ibex_controller.sv", ["ibex/rtl"]),
    ("ibex/rtl/ibex_register_file_ff.sv", ["ibex/rtl"]),
    ("ibex/rtl/ibex_fetch_fifo.sv", ["ibex/rtl"]),
]


def normalize_transcript(text: str) -> str:
    lines = [ln.rstrip() for ln in text.splitlines()]
    return "\n".join(lines).strip()


def unified_diff_snippet(lhs_label: str, lhs: str, rhs_label: str, rhs: str) -> str:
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
    return "\n".join(diff[:40])


def run_svpp(svpp_bin: Path, sv_file: Path, backend: str, threads: int | None) -> dict:
    cmd = [str(svpp_bin), str(sv_file), "--json", "--backend", backend]
    if threads is not None and backend == "parallel":
        cmd.extend(["--threads", str(threads)])
    t0 = time.monotonic()
    try:
        proc = subprocess.run(cmd, capture_output=True, text=True, timeout=30, check=False)
    except subprocess.TimeoutExpired:
        return {
            "schema": "svpp.raw/1",
            "returncode": -1,
            "elapsed_ms": round((time.monotonic() - t0) * 1000.0, 2),
            "stdout": "",
            "stderr": f"sv++ ({backend}) timed out after 30s",
        }
    elapsed_ms = round((time.monotonic() - t0) * 1000.0, 2)
    try:
        payload = json.loads(proc.stdout.strip())
    except json.JSONDecodeError:
        payload = {"schema": "svpp.raw/1", "stdout": proc.stdout, "stderr": proc.stderr}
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
        return None, f"iverilog compile failed (rc={comp.returncode}): {(comp.stderr or comp.stdout).strip()}"

    sim = subprocess.run(
        [str(vvp_bin), str(out_vvp)],
        capture_output=True,
        text=True,
        timeout=30,
        check=False,
    )
    if sim.returncode != 0:
        return None, f"vvp failed (rc={sim.returncode}): {(sim.stderr or sim.stdout).strip()}"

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
            "-Wno-SYNCASYNCNET",
            "-Wno-MULTIDRIVEN",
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
    proc = subprocess.run(
        [str(insim_bin), str(sv_file), "--no-cache"],
        capture_output=True,
        text=True,
        timeout=30,
        check=False,
    )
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


def run_corpus_smoke(svpp_bin: Path, corpus_dir: Path) -> dict:
    if not corpus_dir.is_dir():
        return {
            "enabled": True,
            "skipped": True,
            "reason": f"corpus directory absent: {corpus_dir}",
            "checked": 0,
            "crashes": 0,
            "hangs": 0,
            "invalid_json": 0,
            "clean_zero_err": 0,
            "diag_err": 0,
            "failures": [],
        }

    checked = 0
    crashes = 0
    hangs = 0
    invalid_json = 0
    clean_zero_err = 0
    diag_err = 0
    failures: list[dict] = []

    for rel_sv, rel_incs in CURATED_CORPUS_FILES:
        sv_path = corpus_dir / rel_sv
        if not sv_path.is_file():
            continue
        checked += 1
        cmd = [str(svpp_bin), "check", "--diag-format=json"]
        for rel_inc in rel_incs:
            inc_path = corpus_dir / rel_inc
            if inc_path.is_dir():
                cmd.extend(["-I", str(inc_path)])
        cmd.append(str(sv_path))

        try:
            proc = subprocess.run(cmd, capture_output=True, text=True, timeout=15, check=False)
        except subprocess.TimeoutExpired:
            hangs += 1
            failures.append({"file": rel_sv, "reason": "timeout (>15s)"})
            continue

        if proc.returncode < 0 or proc.returncode not in (0, 1):
            crashes += 1
            failures.append(
                {
                    "file": rel_sv,
                    "reason": f"unexpected exit code {proc.returncode}",
                    "stderr": proc.stderr.strip()[:300],
                }
            )
            continue

        raw_json = proc.stdout.strip() or proc.stderr.strip()
        try:
            parsed = json.loads(raw_json)
            if parsed.get("schema") != "svpp.diagnostics/1":
                raise ValueError(f"unexpected schema: {parsed.get('schema')!r}")
            if not isinstance(parsed.get("diagnostics"), list):
                raise ValueError("missing diagnostics array")
        except Exception as exc:
            invalid_json += 1
            failures.append(
                {
                    "file": rel_sv,
                    "reason": f"invalid diagnostic JSON: {exc}",
                    "output": raw_json[:300],
                }
            )
            continue

        if proc.returncode == 0:
            clean_zero_err += 1
        else:
            diag_err += 1

    return {
        "enabled": True,
        "skipped": False,
        "corpus_dir": str(corpus_dir),
        "checked": checked,
        "clean_zero_err": clean_zero_err,
        "diag_err": diag_err,
        "crashes": crashes,
        "hangs": hangs,
        "invalid_json": invalid_json,
        "ok": (crashes == 0 and hangs == 0 and invalid_json == 0 and checked > 0),
        "failures": failures,
    }


def main() -> int:
    repo_root = Path(__file__).resolve().parent.parent
    parser = argparse.ArgumentParser(description="sv++ curated real-RTL differential & corpus smoke harness")
    parser.add_argument(
        "--svpp",
        type=Path,
        default=repo_root / "out" / "build" / "dev" / "apps" / "svpp" / "sv++",
        help="Path to sv++ binary",
    )
    parser.add_argument(
        "--fixtures-dir",
        type=Path,
        default=repo_root / "tests" / "fixtures" / "rtl",
        help="Directory containing curated RTL .sv fixtures",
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
    parser.add_argument(
        "--insim",
        type=Path,
        default=Path.home() / "Silicon" / "git" / "active" / "insim" / "target" / "release" / "insim",
    )
    parser.add_argument("--no-iverilog", action="store_true")
    parser.add_argument("--no-verilator", action="store_true")
    parser.add_argument("--no-insim", action="store_true")
    parser.add_argument(
        "--svlang-corpus-smoke",
        action="store_true",
        help="Run read-only sv++ check --diag-format=json smoke pass over curated svlang corpus files",
    )
    parser.add_argument(
        "--corpus-dir",
        type=Path,
        default=Path("/Users/mkubavat/Silicon/git/svlang/references/corpus"),
        help="Read-only svlang references/corpus directory",
    )
    args = parser.parse_args()

    if not args.svpp.exists():
        print(
            json.dumps(
                {
                    "schema": "svpp.diff_corpus/1",
                    "error": f"sv++ binary not found at {args.svpp}",
                }
            )
        )
        return 2

    if not args.fixtures_dir.is_dir():
        print(
            json.dumps(
                {
                    "schema": "svpp.diff_corpus/1",
                    "error": f"fixtures directory not found at {args.fixtures_dir}",
                }
            )
        )
        return 2

    fixtures = sorted(args.fixtures_dir.glob("*.sv"))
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

    case_results = []
    all_ok = True

    with tempfile.TemporaryDirectory(prefix="svpp_diff_corpus_") as tmp:
        tmp_dir = Path(tmp)
        for sv_file in fixtures:
            src_text = sv_file.read_text(encoding="utf-8")
            is_4state = "diff-oracle: 4state" in src_text

            scalar = run_svpp(args.svpp, sv_file, "scalar", None)
            parallel = run_svpp(args.svpp, sv_file, "parallel", args.threads)

            scalar_ok = scalar.get("returncode") == 0
            parallel_ok = parallel.get("returncode") == 0
            scalar_out = normalize_transcript(str(scalar.get("stdout", "")))
            parallel_out = normalize_transcript(str(parallel.get("stdout", "")))

            det_ok = (
                scalar_ok
                and parallel_ok
                and scalar_out == parallel_out
                and scalar.get("end_time") == parallel.get("end_time")
            )

            oracles: dict[str, dict] = {}
            fixture_ok = scalar_ok and parallel_ok and det_ok

            if use_iverilog:
                iv_out, iv_err = run_iverilog(args.iverilog, args.vvp, sv_file, tmp_dir)
                if iv_err is not None:
                    oracles["iverilog"] = {"status": "error", "error": iv_err}
                    fixture_ok = False
                else:
                    matched = scalar_ok and (scalar_out == iv_out)
                    entry: dict[str, object] = {"status": "match" if matched else "mismatch"}
                    if not matched:
                        entry["diff"] = unified_diff_snippet("sv++", scalar_out, "iverilog", iv_out or "")
                        fixture_ok = False
                    oracles["iverilog"] = entry

            if use_verilator:
                if is_4state:
                    oracles["verilator"] = {"status": "skipped_4state"}
                else:
                    vlt_out, vlt_err = run_verilator(args.verilator, sv_file, tmp_dir)
                    if vlt_err is not None:
                        oracles["verilator"] = {"status": "error", "error": vlt_err}
                        fixture_ok = False
                    else:
                        matched = scalar_ok and (scalar_out == vlt_out)
                        entry = {"status": "match" if matched else "mismatch"}
                        if not matched:
                            entry["diff"] = unified_diff_snippet("sv++", scalar_out, "verilator", vlt_out or "")
                            fixture_ok = False
                        oracles["verilator"] = entry

            if use_insim:
                in_out, in_err = run_insim(args.insim, sv_file)
                if in_err is not None:
                    oracles["insim"] = {"status": "error", "error": in_err}
                    fixture_ok = False
                else:
                    matched = scalar_ok and (scalar_out == in_out)
                    entry = {"status": "match" if matched else "mismatch"}
                    if not matched:
                        entry["diff"] = unified_diff_snippet("sv++", scalar_out, "insim", in_out or "")
                        fixture_ok = False
                    oracles["insim"] = entry

            if not fixture_ok:
                all_ok = False

            rec: dict[str, object] = {
                "fixture": sv_file.name,
                "ok": fixture_ok,
                "scalar_ok": scalar_ok,
                "parallel_ok": parallel_ok,
                "determinism_ok": det_ok,
                "end_time": scalar.get("end_time"),
                "delta_count": scalar.get("delta_count"),
                "scalar_ms": scalar.get("elapsed_ms"),
                "parallel_ms": parallel.get("elapsed_ms"),
                "oracles": oracles,
            }
            if not scalar_ok:
                rec["svpp_error"] = scalar.get("stderr") or scalar.get("stdout", "")[:400]
            elif not det_ok:
                rec["determinism_diff"] = unified_diff_snippet("scalar", scalar_out, "parallel", parallel_out)
            case_results.append(rec)

    summary: dict[str, object] = {
        "schema": "svpp.diff_corpus/1",
        "total_fixtures": len(fixtures),
        "passed_fixtures": sum(1 for r in case_results if r["ok"]),
        "determinism_passed": sum(1 for r in case_results if r["determinism_ok"]),
        "oracles_enabled": {
            "iverilog": use_iverilog,
            "verilator": use_verilator,
            "insim": use_insim,
        },
        "fixtures": case_results,
    }

    if args.svlang_corpus_smoke:
        smoke = run_corpus_smoke(args.svpp, args.corpus_dir)
        summary["svlang_corpus_smoke"] = smoke
        if not smoke.get("skipped") and not smoke.get("ok"):
            all_ok = False

    print(json.dumps(summary, indent=2))
    return 0 if all_ok else 1


if __name__ == "__main__":
    sys.exit(main())
