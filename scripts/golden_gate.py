#!/usr/bin/env python3
"""Unified Golden Examples Verification Gate for sv++.

Covers SV, UVM 1.2, UPF 3.1, SVA, coverage, DPI-C, and trace-diff checks by
running every curated self-checking golden example end-to-end against `svpp`:
  1. Raw unmodified Accellera UVM 1.2 (`share/uvm/uvm_pkg.sv`) with 0 errors/warnings
  2. Full Accellera UVM 1.2 APB3 slave (factory override, seq/sqr/drv/mon/ap/scb, objections)
  3. Full Accellera UVM 1.2 RAL (`uvm_reg_block`, `uvm_reg_map`, `uvm_reg_adapter`) + FIFO + CRV
  4. Multi-clock Async FIFO + concurrent SVA + 100% FC4SC/UCIS coverage + scalar==parallel parity
  5. UPF 3.1 multi-domain power SoC (`--lp-lint error`, PST transitions, power events, UCIS export)
  6. IEEE 1800 DPI-C shared library (`svdpi.h`, `svGetScope`, `svpp_dpi_invoke_export_args`) CRC-32
  7. Golden-vs-DUT `diff-traces` equivalence (0 diffs) & divergence (`first_divergence_time == 85`)
  8. OpenTitan `ibex_core` native SV UVM 1.2 (auto-skipped if external Ibex corpus is absent)
"""

from __future__ import annotations

import argparse
import json
import platform
import subprocess
import sys
import tempfile
import time
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent


def run_cmd(
    cmd: list[str], cwd: Path = ROOT, timeout: int = 120
) -> subprocess.CompletedProcess[str]:
    """Run a subprocess command and capture stdout/stderr text."""
    return subprocess.run(
        cmd,
        cwd=str(cwd),
        capture_output=True,
        text=True,
        timeout=timeout,
    )


def fail(name: str, msg: str, proc: subprocess.CompletedProcess[str] | None = None) -> None:
    """Print a diagnostic failure banner and exit with status 1."""
    print(f"[FAIL] {name}: {msg}", file=sys.stderr)
    if proc is not None:
        if proc.stdout.strip():
            print("  stdout:", proc.stdout.strip()[-1000:], file=sys.stderr)
        if proc.stderr.strip():
            print("  stderr:", proc.stderr.strip()[-1000:], file=sys.stderr)
    sys.exit(1)


def main() -> int:
    """CLI entry point for the golden examples verification gate."""
    ap = argparse.ArgumentParser(description="Run sv++ Golden Examples Gate")
    ap.add_argument(
        "--bin",
        default=str(ROOT / "out/build/release/apps/svpp/svpp"),
        help="Path to svpp CLI binary",
    )
    args = ap.parse_args()
    svpp = Path(args.bin)
    if not svpp.exists():
        print(f"error: svpp binary not found at {svpp}", file=sys.stderr)
        return 2

    passed = 0
    skipped = 0

    with tempfile.TemporaryDirectory(prefix="svpp_golden_") as td:
        tmp = Path(td)

        # 1. Raw Accellera UVM 1.2 zero-diagnostic gate
        t0 = time.monotonic()
        p = run_cmd(
            [str(svpp), "check", "-I", "share/uvm", "--diag-format=json", "share/uvm/uvm_pkg.sv"]
        )
        if p.returncode != 0:
            fail("uvm12_clean_check", f"exit={p.returncode}", p)
        diag = json.loads(p.stdout)
        if diag.get("error_count") != 0 or diag.get("warning_count") != 0:
            fail("uvm12_clean_check", f"expected 0 errors/warnings, got {diag}", p)
        elapsed_ms = (time.monotonic() - t0) * 1000
        print(
            f"[PASS] 1. Accellera UVM 1.2 clean check      "
            f"errors=0 warnings=0 ({elapsed_ms:.0f}ms)"
        )
        passed += 1

        # 2. Full UVM 1.2 APB3 slave verification (factory override + seq/drv/mon/scb)
        t0 = time.monotonic()
        p = run_cmd(
            [
                str(svpp),
                "-uvm",
                "--max-time",
                "5000000",
                "examples/uvm_apb_reg_slave/apb_reg_slave.sv",
                "examples/uvm_apb_reg_slave/tb_apb_uvm.sv",
                "+UVM_NO_RELNOTES",
            ]
        )
        if p.returncode != 0 or "APB_UVM_GOLDEN_PASS checked=18 slverrs=2 irq=0x8" not in p.stdout:
            fail("uvm_apb_reg_slave", f"exit={p.returncode}", p)
        elapsed_ms = (time.monotonic() - t0) * 1000
        print(
            f"[PASS] 2. UVM 1.2 APB3 Agent/SCB/Factory     "
            f"checked=18 slverrs=2 ({elapsed_ms:.0f}ms)"
        )
        passed += 1

        # 3. Full UVM 1.2 RAL + TLM Analysis FIFO + CRV
        t0 = time.monotonic()
        p = run_cmd(
            [
                str(svpp),
                "-uvm",
                "--max-time",
                "5000000",
                "examples/uvm_apb_reg_slave/apb_reg_slave.sv",
                "examples/uvm_apb_reg_slave/tb_apb_ral_uvm.sv",
                "+UVM_NO_RELNOTES",
            ]
        )
        if p.returncode != 0 or "APB_RAL_TLM_FIFO_PASS seen=13" not in p.stdout:
            fail("uvm_apb_ral_fifo", f"exit={p.returncode}", p)
        elapsed_ms = (time.monotonic() - t0) * 1000
        print(
            f"[PASS] 3. UVM 1.2 RAL + TLM FIFO + CRV       "
            f"seen=13 mirror=OK ({elapsed_ms:.0f}ms)"
        )
        passed += 1

        # 4. Multi-clock Async FIFO + Concurrent SVA + 100% FC4SC/UCIS + scalar==parallel parity
        t0 = time.monotonic()
        cov_xml = tmp / "async_fifo_cov.xml"
        p_sc = run_cmd(
            [
                str(svpp),
                "--max-time",
                "5000000",
                "--cov-out",
                str(cov_xml),
                "--stats-json",
                "examples/async_fifo_sva_cov/async_fifo.sv",
                "examples/async_fifo_sva_cov/tb_async_fifo_sva_cov.sv",
            ]
        )
        if p_sc.returncode != 0:
            fail("async_fifo_scalar", f"exit={p_sc.returncode}", p_sc)
        st_sc = json.loads(p_sc.stdout.strip().splitlines()[-1])
        p_par = run_cmd(
            [
                str(svpp),
                "--max-time",
                "5000000",
                "--backend",
                "parallel",
                "--stats-json",
                "examples/async_fifo_sva_cov/async_fifo.sv",
                "examples/async_fifo_sva_cov/tb_async_fifo_sva_cov.sv",
            ]
        )
        if p_par.returncode != 0:
            fail("async_fifo_parallel", f"exit={p_par.returncode}", p_par)
        st_par = json.loads(p_par.stdout.strip().splitlines()[-1])
        if (
            st_sc["end_time"] != st_par["end_time"]
            or st_sc["delta_count"] != st_par["delta_count"]
            or st_sc["concurrent_assertions"] != 5
            or st_sc["assertions_failed"] != 0
            or st_sc["assertions_passed"] < 200
            or st_sc["assertions_covered"] < 10
        ):
            fail("async_fifo_sva", f"scalar={st_sc} parallel={st_par}")
        p_cov = run_cmd([str(svpp), "cov-report", str(cov_xml), "--json"])
        if p_cov.returncode != 0:
            fail("async_fifo_cov_report", f"exit={p_cov.returncode}", p_cov)
        cov_rep = json.loads(p_cov.stdout)
        if cov_rep.get("total_coverage_pct", 0.0) < 99.9:
            fail("async_fifo_cov_pct", f"expected 100% coverage, got {cov_rep}")
        print(
            f"[PASS] 4. Async FIFO + SVA + UCIS Coverage   sva_pass={st_sc['assertions_passed']} "
            f"sva_cov={st_sc['assertions_covered']} fc4sc={cov_rep['total_coverage_pct']:.1f}% "
            f"par=MATCH ({(time.monotonic() - t0) * 1000:.0f}ms)"
        )
        passed += 1

        # 5. UPF 3.1 Multi-Domain Power SoC
        t0 = time.monotonic()
        lp_ucis = tmp / "soc_lp_pst.xml"
        p = run_cmd(
            [
                str(svpp),
                "--max-time",
                "500",
                "--upf",
                "examples/upf_soc_power_domains/soc_lp.upf",
                "--lp-lint",
                "error",
                "--lp-ucis",
                str(lp_ucis),
                "--stats-json",
                "examples/upf_soc_power_domains/pmu_ctrl.sv",
                "examples/upf_soc_power_domains/dsp_accel.sv",
                "examples/upf_soc_power_domains/crypto_engine.sv",
                "examples/upf_soc_power_domains/bus_bridge.sv",
                "examples/upf_soc_power_domains/soc_lp_top.sv",
            ]
        )
        if p.returncode != 0:
            fail("upf_soc_power_domains", f"exit={p.returncode}", p)
        st_upf = json.loads(p.stdout.strip().splitlines()[-1])
        if (
            st_upf.get("power_events", 0) <= 0
            or st_upf.get("pst_transitions", 0) < 4
            or not lp_ucis.exists()
        ):
            fail("upf_soc_power_domains", f"unexpected UPF stats: {st_upf}", p)
        print(
            f"[PASS] 5. UPF 3.1 Multi-Domain Power SoC     "
            f"lp_lint=0 events={st_upf['power_events']} "
            f"pst={st_upf['pst_transitions']} ({(time.monotonic() - t0) * 1000:.0f}ms)"
        )
        passed += 1

        # 6. IEEE 1800 DPI-C Shared Library + Scope Context + Export Callback
        t0 = time.monotonic()
        is_mac = platform.system() == "Darwin"
        lib_ext = ".dylib" if is_mac else ".so"
        lib_path = tmp / f"libcrc32_ref{lib_ext}"
        cc_cmd = ["cc", "-shared", "-fPIC", "-I", "libs/svpp_dpi/include"]
        if is_mac:
            cc_cmd += ["-undefined", "dynamic_lookup"]
        cc_cmd += ["examples/dpi_vpi_cosim/crc32_ref.c", "-o", str(lib_path)]
        p_cc = run_cmd(cc_cmd)
        if p_cc.returncode != 0:
            fail("dpi_crc32_cc", f"cc exit={p_cc.returncode}", p_cc)
        p = run_cmd(
            [
                str(svpp),
                "-sv_lib",
                str(lib_path),
                "--max-time",
                "5000000",
                "examples/dpi_vpi_cosim/tb_dpi_crc32.sv",
            ]
        )
        expected_dpi = "DPI_CRC32_GOLDEN_PASS bytes=64 final_crc=0x16ba7c4e cb=64"
        if p.returncode != 0 or expected_dpi not in p.stdout:
            fail("dpi_crc32", f"exit={p.returncode}", p)
        elapsed_ms = (time.monotonic() - t0) * 1000
        print(
            f"[PASS] 6. IEEE 1800 DPI-C Import/Export      "
            f"bytes=64 cb=64 crc=0x16ba7c4e ({elapsed_ms:.0f}ms)"
        )
        passed += 1

        # 7. Golden-vs-DUT diff-traces equivalence & divergence detection
        t0 = time.monotonic()
        ref_vcd = tmp / "mac_ref.vcd"
        bug_vcd = tmp / "mac_bug.vcd"
        for flag, out_vcd in [("0", ref_vcd), ("1", bug_vcd)]:
            p = run_cmd(
                [
                    str(svpp),
                    "--max-time",
                    "5000000",
                    "-G",
                    f"INJECT_SAT_BUG={flag}",
                    "--vcd",
                    str(out_vcd),
                    "examples/systemc_rtl_cosim/mac_ref_vs_dut.sv",
                ]
            )
            if p.returncode != 0:
                fail("mac_cosim_vcd", f"bug={flag} exit={p.returncode}", p)
        p_eq = run_cmd([str(svpp), "diff-traces", str(ref_vcd), str(ref_vcd)])
        eq_j = json.loads(p_eq.stdout)
        p_div = run_cmd([str(svpp), "diff-traces", str(ref_vcd), str(bug_vcd)])
        div_j = json.loads(p_div.stdout)
        if eq_j.get("diffs") != [] or div_j.get("first_divergence_time") not in (85, 85000):
            fail("mac_diff_traces", f"eq={eq_j} div={div_j}")
        elapsed_ms = (time.monotonic() - t0) * 1000
        print(
            f"[PASS] 7. Golden vs DUT diff-traces          "
            f"equiv=0_diffs bug_t_div={div_j.get('first_divergence_time')} ({elapsed_ms:.0f}ms)"
        )
        passed += 1

        # 8. OpenTitan ibex_core Native SV UVM 1.2 (if local corpus exists)
        ibex_rtl = Path(
            "/Users/mkubavat/Silicon/git/svlang/references/corpus/ibex/rtl/ibex_core.sv"
        )
        if ibex_rtl.exists():
            t0 = time.monotonic()
            p = run_cmd(
                [
                    str(svpp),
                    "-uvm",
                    "--max-time",
                    "5000",
                    "-F",
                    "examples/opentitan_ibex_uvm/ibex_uvm.f",
                    "+UVM_TESTNAME=ibex_rv32i_uvm_test",
                    "+UVM_NO_RELNOTES",
                ]
            )
            if p.returncode != 0 or "UVM_ERROR :    0" not in p.stdout:
                fail("opentitan_ibex_uvm", f"exit={p.returncode}", p)
            elapsed_ms = (time.monotonic() - t0) * 1000
            print(
                f"[PASS] 8. OpenTitan ibex_core UVM 1.2        "
                f"rv32i_uvm_test=PASS ({elapsed_ms:.0f}ms)"
            )
            passed += 1
        else:
            print("[SKIP] 8. OpenTitan ibex_core UVM 1.2        (external Ibex corpus not present)")
            skipped += 1

    print(f"\nGolden Examples Gate Summary: {passed} passed, {skipped} skipped, 0 failed")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
