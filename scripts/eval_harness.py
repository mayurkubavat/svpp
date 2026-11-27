#!/usr/bin/env python3
"""AlphaEvolve-style automated evaluation & differential oracle harness for svrun.

Scores the current svrun build on three objective axes and emits JSON (`schema: svrun.eval/1`):
  1. Conformance parity against an optional local reference simulator (default: ~/Silicon/git/active/insim).
  2. Bit-exact determinism between `--backend scalar` and `--backend parallel`.
  3. Throughput telemetry (`deltas_per_sec`, `wall_us`) on Apple Silicon / host CPU.
"""

from __future__ import annotations

import argparse
import json
import os
import subprocess
import sys
import tempfile
from pathlib import Path

BUILTIN_CASES: list[tuple[str, str]] = [
    (
        "counter_reset",
        """module counter_reset;
  logic clk = 0, rst = 1;
  logic [3:0] count = 0;
  always #5 clk = ~clk;
  always_ff @(posedge clk) count <= rst ? 4'd0 : count + 4'd1;
  initial begin
    #12 rst = 0;
    repeat (5) @(posedge clk);
    #1 $display("t=%0t count=%0d", $time, count);
    $finish;
  end
endmodule
""",
    ),
    (
        "nba_regions",
        """module nba_regions;
  logic [7:0] a = 8'd10, b = 8'd20;
  initial begin
    $strobe("post a=%0d b=%0d", a, b);
    a <= b;
    b <= a;
    $display("act a=%0d b=%0d", a, b);
    #0 $display("inact a=%0d b=%0d", a, b);
    #1 $finish;
  end
endmodule
""",
    ),
    (
        "wide_cones",
        """module wide_cones;
  logic [7:0] x = 8'd1;
  logic [7:0] c0, c1, c2, c3, c4, c5, c6, c7, total;
  assign c0 = x + 8'd1;
  assign c1 = x + 8'd2;
  assign c2 = x + 8'd3;
  assign c3 = x + 8'd4;
  assign c4 = x + 8'd5;
  assign c5 = x + 8'd6;
  assign c6 = x + 8'd7;
  assign c7 = x + 8'd8;
  assign total = c0 ^ c1 ^ c2 ^ c3 ^ c4 ^ c5 ^ c6 ^ c7;
  initial begin
    for (int i = 0; i < 16; i++) begin
      #5 x = i[7:0] * 8'd3 + 8'd1;
      #1 $display("i=%0d total=%0h", i, total);
    end
    $finish;
  end
endmodule
""",
    ),
]


def run_svrun(bin_path: Path, sv_file: Path, backend: str, threads: int | None) -> dict:
    cmd = [str(bin_path), str(sv_file), "--json", "--backend", backend]
    if threads is not None and backend == "parallel":
        cmd.extend(["--threads", str(threads)])
    proc = subprocess.run(cmd, capture_output=True, text=True, check=False)
    try:
        payload = json.loads(proc.stdout.strip())
    except json.JSONDecodeError:
        payload = {"schema": "svrun.raw/1", "stdout": proc.stdout, "stderr": proc.stderr}
    payload["returncode"] = proc.returncode
    return payload


def run_oracle(oracle_bin: Path, sv_file: Path) -> str | None:
    proc = subprocess.run(
        [str(oracle_bin), str(sv_file), "--no-cache"],
        capture_output=True,
        text=True,
        check=False,
    )
    if proc.returncode != 0:
        return None
    # Strip insim startup banner and finish footer lines.
    lines = [
        ln
        for ln in proc.stdout.splitlines()
        if not ln.startswith("=== insim ")
        and not ln.startswith("git ")
        and not ln.startswith("Simulation finished at time ")
    ]
    return "\n".join(lines).strip()


def main() -> int:
    parser = argparse.ArgumentParser(description="svrun automated evaluation & differential harness")
    parser.add_argument(
        "--svrun",
        type=Path,
        default=Path(__file__).resolve().parent.parent / "target" / "release" / "svrun",
        help="Path to svrun binary (default: target/release/svrun)",
    )
    parser.add_argument(
        "--oracle",
        type=Path,
        default=Path.home() / "Silicon" / "git" / "active" / "insim" / "target" / "release" / "insim",
        help="Optional reference simulator binary for differential parity checks",
    )
    parser.add_argument("--threads", type=int, default=4, help="Threads for --backend parallel")
    parser.add_argument("--cases-dir", type=Path, default=None, help="Optional directory of extra .sv cases")
    args = parser.parse_args()

    if not args.svrun.exists():
        print(
            json.dumps(
                {
                    "schema": "svrun.eval/1",
                    "error": f"svrun binary not found at {args.svrun}; build with `cargo build --release --all-features`",
                }
            )
        )
        return 2

    use_oracle = args.oracle.exists()
    cases: list[tuple[str, str]] = list(BUILTIN_CASES)
    if args.cases_dir and args.cases_dir.is_dir():
        for p in sorted(args.cases_dir.glob("*.sv")):
            cases.append((p.stem, p.read_text()))

    results = []
    passed = 0
    determinism_ok = 0
    oracle_checked = 0
    oracle_matched = 0
    total_deltas = 0
    total_wall_us = 0

    with tempfile.TemporaryDirectory(prefix="svrun_eval_") as tmp:
        for name, src in cases:
            sv_path = Path(tmp) / f"{name}.sv"
            sv_path.write_text(src)

            scalar = run_svrun(args.svrun, sv_path, "scalar", None)
            parallel = run_svrun(args.svrun, sv_path, "parallel", args.threads)

            ok = scalar.get("returncode") == 0 and parallel.get("returncode") == 0
            det = ok and scalar.get("stdout") == parallel.get("stdout") and scalar.get("end_time") == parallel.get("end_time")
            if ok:
                passed += 1
            if det:
                determinism_ok += 1

            total_deltas += int(scalar.get("delta_count", 0))
            total_wall_us += int(scalar.get("wall_us", 0))

            oracle_match = None
            if use_oracle:
                oracle_out = run_oracle(args.oracle, sv_path)
                if oracle_out is not None:
                    oracle_checked += 1
                    oracle_match = scalar.get("stdout", "").strip() == oracle_out
                    if oracle_match:
                        oracle_matched += 1

            results.append(
                {
                    "case": name,
                    "ok": ok,
                    "determinism_ok": det,
                    "oracle_match": oracle_match,
                    "end_time": scalar.get("end_time"),
                    "delta_count": scalar.get("delta_count"),
                    "scalar_wall_us": scalar.get("wall_us"),
                    "parallel_wall_us": parallel.get("wall_us"),
                }
            )

    deltas_per_sec = (total_deltas * 1_000_000.0 / total_wall_us) if total_wall_us > 0 else 0.0
    summary = {
        "schema": "svrun.eval/1",
        "total_cases": len(cases),
        "passed": passed,
        "determinism_passed": determinism_ok,
        "oracle_available": use_oracle,
        "oracle_checked": oracle_checked,
        "oracle_matched": oracle_matched,
        "total_deltas": total_deltas,
        "total_wall_us": total_wall_us,
        "deltas_per_sec": round(deltas_per_sec, 2),
        "cases": results,
    }
    print(json.dumps(summary, indent=2))
    all_good = passed == len(cases) and determinism_ok == len(cases) and oracle_matched == oracle_checked
    return 0 if all_good else 1


if __name__ == "__main__":
    sys.exit(main())
