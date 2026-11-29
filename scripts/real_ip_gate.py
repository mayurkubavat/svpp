#!/usr/bin/env python3
"""Real Open-Source Silicon IP Cycle-Accurate Differential Gate & Upstream UVM 1.2 Probe.

Runs cycle-accurate self-checking differential testbenches under `tests/compliance/real_ip/`
against unmodified read-only upstream silicon RTL (PULP `common_cells` & lowRISC `ibex`)
located on disk at `--corpus` (default: `/Users/mkubavat/Silicon/git/svlang/references/corpus`):

  1. `cc_lzc`                  (PULP common_cells leading/trailing-zero counter tree)
  2. `cc_fifo`                 (PULP common_cells synchronous + fall-through FIFO)
  3. `cc_rr_arb_tree`          (PULP common_cells fair round-robin + lock-in binary arb tree)
  4. `ibex_compressed_decoder` (lowRISC Ibex RV32C Zca+Zcb compressed instruction decoder)
  5. `ibex_alu`                (lowRISC Ibex full RV32IMCB ALU with RV32BFull bitmanip)

For every block, compares cycle-by-cycle transcripts across:
  - `sv++ --backend scalar`
  - `sv++ --backend parallel --threads 4` (100% determinism parity)
  - `verilator --binary --timing`         (100% cycle-accurate reference parity)

With `--uvm12-probe`, also probes unmodified read-only upstream Accellera `uvm-1.2/src/uvm_pkg.sv`
with a minimal UVM testbench and reports exact milestone status (parse / elaborate / lower / sim)
and remaining blocker diagnostics without inflating or hiding failures.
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
from dataclasses import dataclass
from pathlib import Path


DEFAULT_CORPUS = Path("/Users/mkubavat/Silicon/git/svlang/references/corpus")


@dataclass(frozen=True)
class RealIpTarget:
    name: str
    family: str
    top: str
    tb_rel: str
    rtl_rels: tuple[str, ...]
    inc_rels: tuple[str, ...]
    defines: tuple[str, ...]


REAL_IP_TARGETS: tuple[RealIpTarget, ...] = (
    RealIpTarget(
        name="cc_lzc",
        family="PULP common_cells",
        top="tb_cc_lzc",
        tb_rel="tests/compliance/real_ip/tb_cc_lzc.sv",
        rtl_rels=(
            "common_cells/src/cc_pkg.sv",
            "common_cells/src/cc_lzc.sv",
        ),
        inc_rels=("common_cells/include",),
        defines=("COMMON_CELLS_ASSERTS_OFF",),
    ),
    RealIpTarget(
        name="cc_fifo",
        family="PULP common_cells",
        top="tb_cc_fifo",
        tb_rel="tests/compliance/real_ip/tb_cc_fifo.sv",
        rtl_rels=(
            "common_cells/src/cc_pkg.sv",
            "common_cells/src/cc_fifo.sv",
        ),
        inc_rels=("common_cells/include",),
        defines=("COMMON_CELLS_ASSERTS_OFF",),
    ),
    RealIpTarget(
        name="cc_rr_arb_tree",
        family="PULP common_cells",
        top="tb_cc_rr_arb_tree",
        tb_rel="tests/compliance/real_ip/tb_cc_rr_arb_tree.sv",
        rtl_rels=(
            "common_cells/src/cc_pkg.sv",
            "common_cells/src/cc_lzc.sv",
            "common_cells/src/cc_rr_arb_tree.sv",
        ),
        inc_rels=("common_cells/include",),
        defines=("COMMON_CELLS_ASSERTS_OFF",),
    ),
    RealIpTarget(
        name="ibex_compressed_decoder",
        family="lowRISC Ibex",
        top="tb_ibex_compressed_decoder",
        tb_rel="tests/compliance/real_ip/tb_ibex_compressed_decoder.sv",
        rtl_rels=(
            "ibex/vendor/lowrisc_ip/ip/prim/rtl/prim_cipher_pkg.sv",
            "ibex/rtl/ibex_pkg.sv",
            "ibex/rtl/ibex_compressed_decoder.sv",
        ),
        inc_rels=(
            "ibex/rtl",
            "ibex/vendor/lowrisc_ip/ip/prim/rtl",
        ),
        defines=("SYNTHESIS",),
    ),
    RealIpTarget(
        name="ibex_alu",
        family="lowRISC Ibex",
        top="tb_ibex_alu",
        tb_rel="tests/compliance/real_ip/tb_ibex_alu.sv",
        rtl_rels=(
            "ibex/vendor/lowrisc_ip/ip/prim/rtl/prim_cipher_pkg.sv",
            "ibex/rtl/ibex_pkg.sv",
            "ibex/rtl/ibex_alu.sv",
        ),
        inc_rels=(
            "ibex/rtl",
            "ibex/vendor/lowrisc_ip/ip/prim/rtl",
        ),
        defines=("SYNTHESIS",),
    ),
    RealIpTarget(
        name="ibex_core",
        family="lowRISC Ibex (OpenTitan CPU)",
        top="tb_ibex_core",
        tb_rel="tests/compliance/real_ip/tb_ibex_core.sv",
        rtl_rels=(
            "ibex/vendor/lowrisc_ip/ip/prim/rtl/prim_cipher_pkg.sv",
            "ibex/rtl/ibex_pkg.sv",
            "ibex/rtl/ibex_cheriot_pkg.sv",
            "ibex/rtl/ibex_csr.sv",
            "ibex/rtl/ibex_alu.sv",
            "ibex/rtl/ibex_compressed_decoder.sv",
            "ibex/rtl/ibex_decoder.sv",
            "ibex/rtl/ibex_controller.sv",
            "ibex/rtl/ibex_counter.sv",
            "ibex/rtl/ibex_cs_registers.sv",
            "ibex/rtl/ibex_ex_block.sv",
            "ibex/rtl/ibex_fetch_fifo.sv",
            "ibex/rtl/ibex_id_stage.sv",
            "ibex/rtl/ibex_if_stage.sv",
            "ibex/rtl/ibex_load_store_unit.sv",
            "ibex/rtl/ibex_multdiv_fast.sv",
            "ibex/rtl/ibex_multdiv_slow.sv",
            "ibex/rtl/ibex_prefetch_buffer.sv",
            "ibex/rtl/ibex_register_file_ff.sv",
            "ibex/rtl/ibex_wb_stage.sv",
            "ibex/rtl/ibex_core.sv",
        ),
        inc_rels=(
            "ibex/rtl",
            "ibex/vendor/lowrisc_ip/ip/prim/rtl",
            "ibex/vendor/lowrisc_ip/dv/sv/dv_utils",
        ),
        defines=("SYNTHESIS",),
    ),
)


def normalize_transcript(text: str) -> str:
    return "\n".join(ln.rstrip() for ln in text.splitlines()).strip()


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


def resolve_svpp_bin(repo_root: Path, explicit: str | None) -> Path:
    if explicit:
        p = Path(explicit)
        if p.is_file():
            return p
        # Gracefully accept `apps/svpp-cli/sv++` alias if caller passes legacy path.
        alt = Path(str(explicit).replace("apps/svpp-cli/sv++", "apps/svpp/sv++"))
        if alt.is_file():
            return alt
        raise FileNotFoundError(f"sv++ binary not found at {p}")
    for cand in (
        repo_root / "out/build/dev/apps/svpp/sv++",
        repo_root / "out/build/release/apps/svpp/sv++",
    ):
        if cand.is_file():
            return cand
    raise FileNotFoundError("could not locate built sv++ binary; pass --svpp <path>")


def run_svpp_sim(
    svpp_bin: Path,
    files: list[Path],
    inc_dirs: list[Path],
    defines: tuple[str, ...],
    top: str,
    backend: str,
    threads: int | None,
) -> dict:
    cmd = [str(svpp_bin), "--json", "--top", top, "--backend", backend]
    if threads is not None and backend == "parallel":
        cmd.extend(["--threads", str(threads)])
    for inc in inc_dirs:
        cmd.extend(["-I", str(inc)])
    for d in defines:
        cmd.extend(["-D", d])
    cmd.extend(str(f) for f in files)

    t0 = time.monotonic()
    try:
        proc = subprocess.run(cmd, capture_output=True, text=True, timeout=60, check=False)
    except subprocess.TimeoutExpired:
        return {
            "returncode": -1,
            "elapsed_ms": round((time.monotonic() - t0) * 1000.0, 2),
            "stdout": "",
            "stderr": f"sv++ ({backend}) timed out after 60s",
        }
    elapsed_ms = round((time.monotonic() - t0) * 1000.0, 2)
    try:
        payload = json.loads(proc.stdout.strip())
    except json.JSONDecodeError:
        payload = {"stdout": proc.stdout, "stderr": proc.stderr}
    payload["returncode"] = proc.returncode
    payload["elapsed_ms"] = elapsed_ms
    if proc.stderr.strip():
        payload["stderr"] = proc.stderr.strip()
    return payload


def run_verilator_sim(
    verilator_bin: Path,
    files: list[Path],
    inc_dirs: list[Path],
    defines: tuple[str, ...],
    top: str,
    tmp_dir: Path,
    tag: str,
) -> tuple[str | None, str | None, float]:
    obj_dir = tmp_dir / f"vlt_{tag}"
    cmd = [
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
        "-Wno-UNSIGNED",
        "-Wno-CMPCONST",
        "-Wno-DECLFILENAME",
        "-Wno-PINCONNECTEMPTY",
        "-Wno-UNUSED",
        "--top-module",
        top,
        "-Mdir",
        str(obj_dir),
        "-o",
        "Vsim",
    ]
    for inc in inc_dirs:
        cmd.append(f"-I{inc}")
    for d in defines:
        cmd.append(f"-D{d}")
    cmd.extend(str(f) for f in files)

    t0 = time.monotonic()
    try:
        comp = subprocess.run(cmd, capture_output=True, text=True, timeout=120, check=False)
    except subprocess.TimeoutExpired:
        return None, "verilator compile timed out after 120s", round((time.monotonic() - t0) * 1000.0, 2)
    if comp.returncode != 0:
        detail = (comp.stderr or comp.stdout).strip()[:500]
        return None, f"verilator compile failed (rc={comp.returncode}): {detail}", round((time.monotonic() - t0) * 1000.0, 2)

    sim_bin = obj_dir / "Vsim"
    if not sim_bin.is_file():
        return None, f"verilator binary missing at {sim_bin}", round((time.monotonic() - t0) * 1000.0, 2)

    try:
        sim = subprocess.run([str(sim_bin)], capture_output=True, text=True, timeout=60, check=False)
    except subprocess.TimeoutExpired:
        return None, "verilator sim timed out after 60s", round((time.monotonic() - t0) * 1000.0, 2)
    elapsed_ms = round((time.monotonic() - t0) * 1000.0, 2)
    if sim.returncode != 0:
        detail = (sim.stderr or sim.stdout).strip()[:500]
        return None, f"verilator sim failed (rc={sim.returncode}): {detail}", elapsed_ms

    finish_re = re.compile(r"^- .*:\d+: Verilog \$finish$")
    lines = [
        ln
        for ln in sim.stdout.splitlines()
        if not finish_re.match(ln)
        and not ln.startswith("- S i m u l a t i o n")
        and not ln.startswith("- Verilator: ")
    ]
    return normalize_transcript("\n".join(lines)), None, elapsed_ms


def run_uvm12_probe(svpp_bin: Path, corpus_dir: Path, tmp_dir: Path) -> dict:
    uvm_pkg = corpus_dir / "uvm-1.2/src/uvm_pkg.sv"
    uvm_inc = corpus_dir / "uvm-1.2/src"
    if not uvm_pkg.is_file():
        return {
            "enabled": True,
            "skipped": True,
            "reason": f"upstream uvm-1.2 absent at {uvm_pkg}",
        }

    tb_path = tmp_dir / "uvm12_probe_tb.sv"
    tb_path.write_text(
        '`include "uvm_macros.svh"\n'
        "module uvm12_probe_tb;\n"
        "  import uvm_pkg::*;\n"
        "  class probe_obj extends uvm_object;\n"
        "    function new(string name = \"probe_obj\");\n"
        "      super.new(name);\n"
        "    endfunction\n"
        "  endclass\n"
        "  initial begin\n"
        "    probe_obj o;\n"
        "    o = new(\"p0\");\n"
        '    $display("UVM12_PROBE_SIM_OK name=%s", o.get_name());\n'
        "    $finish;\n"
        "  end\n"
        "endmodule\n",
        encoding="utf-8",
    )

    check_cmd = [
        str(svpp_bin),
        "check",
        "--diag-format=json",
        "--top",
        "uvm12_probe_tb",
        "-I",
        str(uvm_inc),
        str(uvm_pkg),
        str(tb_path),
    ]
    t0 = time.monotonic()
    try:
        chk = subprocess.run(check_cmd, capture_output=True, text=True, timeout=60, check=False)
    except subprocess.TimeoutExpired:
        return {
            "enabled": True,
            "skipped": False,
            "check_rc": -1,
            "parse_ok": False,
            "elaborate_ok": False,
            "lower_ok": False,
            "simulate_ok": False,
            "error": "uvm-1.2 probe timed out after 60s",
        }
    check_ms = round((time.monotonic() - t0) * 1000.0, 2)

    diags: list[dict] = []
    parse_errors = 0
    elab_or_lower_errors = 0
    error_codes: dict[str, int] = {}
    sample_errors: list[str] = []

    raw_json = (chk.stdout or "").strip() or (chk.stderr or "").strip()
    try:
        parsed = json.loads(raw_json)
        diags = parsed.get("diagnostics", [])
    except json.JSONDecodeError:
        diags = []

    for d in diags:
        if d.get("severity") != "error":
            continue
        code = str(d.get("code", "E?"))
        error_codes[code] = error_codes.get(code, 0) + 1
        if code.startswith("E1") or code.startswith("E2"):
            parse_errors += 1
        else:
            elab_or_lower_errors += 1
        if len(sample_errors) < 10:
            loc = d.get("location", {})
            fname = Path(str(loc.get("file", ""))).name
            line = loc.get("line", 0)
            sample_errors.append(f"{fname}:{line} [{code}] {d.get('message', '')}")

    total_errors = parse_errors + elab_or_lower_errors
    crashed = (chk.returncode < 0 or chk.returncode >= 128)
    parse_ok = (not crashed and parse_errors == 0)
    check_ok = (not crashed and chk.returncode == 0 and total_errors == 0)

    sim_ok = False
    sim_stdout = ""
    sim_ms = 0.0
    sim_rc: int | None = None
    if check_ok:
        sim_res = run_svpp_sim(
            svpp_bin,
            [uvm_pkg, tb_path],
            [uvm_inc],
            (),
            "uvm12_probe_tb",
            "scalar",
            None,
        )
        sim_rc = sim_res.get("returncode")
        sim_ms = sim_res.get("elapsed_ms", 0.0)
        sim_stdout = normalize_transcript(str(sim_res.get("stdout", "")))
        sim_ok = (sim_rc == 0 and "UVM12_PROBE_SIM_OK" in sim_stdout)

    return {
        "enabled": True,
        "skipped": False,
        "uvm_pkg": str(uvm_pkg),
        "check_rc": chk.returncode,
        "crashed": crashed,
        "check_ms": check_ms,
        "parse_errors": parse_errors,
        "elab_lower_errors": elab_or_lower_errors,
        "total_errors": total_errors,
        "parse_ok": parse_ok,
        "elaborate_lower_ok": check_ok,
        "simulate_ok": sim_ok,
        "sim_rc": sim_rc,
        "sim_ms": sim_ms,
        "sim_stdout": sim_stdout,
        "error_codes": error_codes,
        "sample_errors": sample_errors,
    }


def main() -> int:
    ap = argparse.ArgumentParser(description="sv++ Real Open-Source Silicon IP & UVM 1.2 Gate")
    ap.add_argument("--svpp", default=None, help="Path to sv++ executable")
    ap.add_argument("--corpus", default=str(DEFAULT_CORPUS), help="Read-only corpus root directory")
    ap.add_argument("--threads", type=int, default=4, help="Thread count for parallel backend")
    ap.add_argument("--only", default=None, help="Run only one target by name")
    ap.add_argument("--uvm12-probe", action="store_true", help="Run upstream Accellera uvm-1.2 probe")
    ap.add_argument("--json", action="store_true", help="Emit structured JSON report to stdout")
    args = ap.parse_args()

    repo_root = Path(__file__).resolve().parent.parent
    svpp_bin = resolve_svpp_bin(repo_root, args.svpp)
    corpus_dir = Path(args.corpus)
    verilator_path = shutil.which("verilator")
    verilator_bin = Path(verilator_path) if verilator_path else None

    results: list[dict] = []
    skipped_external = False
    passed = 0
    failed = 0

    with tempfile.TemporaryDirectory(prefix="svpp_real_ip_") as tmp_s:
        tmp_dir = Path(tmp_s)

        if not corpus_dir.is_dir():
            skipped_external = True
            if not args.json:
                print(f"SKIP: external read-only corpus directory absent: {corpus_dir}")
        else:
            targets = [t for t in REAL_IP_TARGETS if not args.only or t.name == args.only]
            for tgt in targets:
                tb_path = repo_root / tgt.tb_rel
                rtl_paths = [corpus_dir / rel for rel in tgt.rtl_rels]
                inc_paths = [corpus_dir / rel for rel in tgt.inc_rels if (corpus_dir / rel).is_dir()]
                missing = [str(p) for p in rtl_paths if not p.is_file()]
                if missing:
                    results.append({
                        "name": tgt.name,
                        "family": tgt.family,
                        "status": "skipped",
                        "reason": f"missing read-only RTL: {', '.join(missing)}",
                    })
                    continue

                all_files = rtl_paths + [tb_path]
                scalar = run_svpp_sim(svpp_bin, all_files, inc_paths, tgt.defines, tgt.top, "scalar", None)
                parallel = run_svpp_sim(svpp_bin, all_files, inc_paths, tgt.defines, tgt.top, "parallel", args.threads)

                s_out = normalize_transcript(str(scalar.get("stdout", "")))
                p_out = normalize_transcript(str(parallel.get("stdout", "")))
                line_count = len(s_out.splitlines()) if s_out else 0

                entry: dict = {
                    "name": tgt.name,
                    "family": tgt.family,
                    "top": tgt.top,
                    "lines": line_count,
                    "scalar_rc": scalar.get("returncode"),
                    "parallel_rc": parallel.get("returncode"),
                    "scalar_ms": scalar.get("elapsed_ms"),
                    "parallel_ms": parallel.get("elapsed_ms"),
                    "scalar_parallel_match": (scalar.get("returncode") == 0 and parallel.get("returncode") == 0 and s_out == p_out),
                    "verilator_status": "unavailable",
                    "verilator_match": None,
                    "verilator_ms": None,
                    "errors": [],
                }

                if scalar.get("returncode") != 0:
                    entry["errors"].append(f"sv++ scalar failed (rc={scalar.get('returncode')}): {scalar.get('stderr', scalar.get('message', ''))[:400]}")
                if parallel.get("returncode") != 0:
                    entry["errors"].append(f"sv++ parallel failed (rc={parallel.get('returncode')}): {parallel.get('stderr', parallel.get('message', ''))[:400]}")
                if scalar.get("returncode") == 0 and parallel.get("returncode") == 0 and s_out != p_out:
                    entry["errors"].append("scalar != parallel:\n" + unified_diff_snippet("scalar", s_out, "parallel", p_out))
                if line_count == 0 and scalar.get("returncode") == 0:
                    entry["errors"].append("empty transcript (0 output lines)")

                if verilator_bin is not None:
                    v_out, v_err, v_ms = run_verilator_sim(
                        verilator_bin, all_files, inc_paths, tgt.defines, tgt.top, tmp_dir, tgt.name
                    )
                    entry["verilator_ms"] = v_ms
                    if v_err is not None:
                        entry["verilator_status"] = "error"
                        entry["verilator_match"] = False
                        entry["errors"].append(v_err)
                    else:
                        entry["verilator_status"] = "ok"
                        entry["verilator_match"] = (s_out == v_out)
                        if s_out != v_out:
                            entry["errors"].append(
                                "sv++ != verilator:\n" + unified_diff_snippet("sv++", s_out, "verilator", v_out or "")
                            )

                ok = len(entry["errors"]) == 0
                entry["status"] = "pass" if ok else "fail"
                if ok:
                    passed += 1
                else:
                    failed += 1
                results.append(entry)

                if not args.json:
                    v_tag = (
                        "verilator=MATCH"
                        if entry["verilator_match"] is True
                        else ("verilator=MISMATCH" if entry["verilator_match"] is False else f"verilator={entry['verilator_status']}")
                    )
                    sp_tag = "det=OK" if entry["scalar_parallel_match"] else "det=FAIL"
                    print(
                        f"[{'PASS' if ok else 'FAIL'}] {tgt.name:24s} ({tgt.family:17s}) "
                        f"lines={line_count:4d} {sp_tag:8s} {v_tag:18s} "
                        f"sv++={entry['scalar_ms']}ms par={entry['parallel_ms']}ms vlt={entry['verilator_ms']}ms"
                    )
                    for e in entry["errors"]:
                        print(f"       -> {e}")

        uvm_report = run_uvm12_probe(svpp_bin, corpus_dir, tmp_dir) if args.uvm12_probe else None

    if args.uvm12_probe and not args.json and uvm_report is not None:
        print("\n=== Upstream Accellera uvm-1.2 Elaboration & Smoke Probe ===")
        if uvm_report.get("skipped"):
            print(f"SKIP: {uvm_report.get('reason')}")
        else:
            print(
                f"parse_ok={uvm_report['parse_ok']} (parse_errors={uvm_report['parse_errors']}), "
                f"elaborate_lower_ok={uvm_report['elaborate_lower_ok']} "
                f"(elab_lower_errors={uvm_report['elab_lower_errors']}), "
                f"simulate_ok={uvm_report['simulate_ok']} "
                f"(check={uvm_report['check_ms']}ms)"
            )
            if uvm_report.get("error_codes"):
                print(f"error_codes={uvm_report['error_codes']}")
            for s in uvm_report.get("sample_errors", []):
                print(f"  blocker: {s}")
            if uvm_report.get("sim_stdout"):
                print(f"  sim_stdout: {uvm_report['sim_stdout']}")

    report = {
        "schema": "svpp.real_ip_gate/1",
        "svpp": str(svpp_bin),
        "corpus": str(corpus_dir),
        "skipped_external": skipped_external,
        "verilator": str(verilator_bin) if verilator_bin else None,
        "passed": passed,
        "failed": failed,
        "total": passed + failed,
        "targets": results,
        "uvm12_probe": uvm_report,
    }
    if args.json:
        print(json.dumps(report, indent=2))
    else:
        print(f"\nReal-IP Gate Summary: {passed}/{passed + failed} passed, {failed} failed")

    return 0 if failed == 0 else 1


if __name__ == "__main__":
    sys.exit(main())
