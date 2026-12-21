#!/usr/bin/env python3
"""IEEE 1800-2023 Clause-by-Clause Conformance Harness & Scoreboard for sv++.

Runs the read-only local `sv-tests` chapter suite (IEEE 1800 chapters 5–26)
against `sv++` (`sv++ check --preprocess-only` for preprocessing-only tests,
`sv++ check` for parsing/elaboration tests and
`sv++ --max-time ...` for simulation tests) using a parallel worker pool.

Classifies every test honestly:
  - PASS    : expected pass -> exit 0 (and all `:assert:` log lines pass for simulation),
              or `:should_fail:` / `:should_fail_because:` -> compilation or simulation
              failure (not usage, unsupported, or timeout)
  - FAIL    : unexpected diagnostic/runtime failure on valid test, failed `:assert:`,
              or false accept (exit 0) on a `:should_fail:` test
  - CRASH   : signal termination (rc < 0 or rc >= 126) — MUST be 0
  - TIMEOUT : wall-clock timeout exceeded — MUST be 0

Missing external corpus or empty selections exit 2. Use --chapter in-repo or
--smoke for local fixtures. Any failed, incomplete, crashed or timed-out test
exits 1. Negative cases default to compiler rejection. New negatives outside the
reviewed set must provide :expected_diagnostic:. Fixtures may also declare
:rejection_phase: runtime and :assert_count: for dynamic marker counts.
"""

from __future__ import annotations

import argparse
import ast
import concurrent.futures
import hashlib
import json
import os
import re
import shutil
import subprocess
import sys
import tempfile
import time
from collections import Counter, defaultdict
from dataclasses import asdict, dataclass, field
from datetime import datetime, timezone
from pathlib import Path
from typing import Any

if __package__:
    from . import ieee_verdict as verdict
else:
    import ieee_verdict as verdict

DEFAULT_SV_TESTS_DIR = Path(__file__).resolve().parents[2] / "svlang/references/corpus/sv-tests"

IEEE_CHAPTER_TITLES: dict[str, str] = {
    "chapter-5": "§5 Lexical conventions",
    "chapter-6": "§6 Data types",
    "chapter-7": "§7 Aggregate data types",
    "chapter-8": "§8 Classes",
    "chapter-9": "§9 Processes",
    "chapter-10": "§10 Assignment statements",
    "chapter-11": "§11 Operators and expressions",
    "chapter-12": "§12 Procedural programming statements",
    "chapter-13": "§13 Tasks and functions",
    "chapter-14": "§14 Clocking blocks",
    "chapter-15": "§15 Interprocess synchronization",
    "chapter-16": "§16 Assertions (SVA)",
    "chapter-18": "§18 Constrained random value generation",
    "chapter-20": "§20 Utility system tasks and functions",
    "chapter-21": "§21 Input/output system tasks and functions",
    "chapter-22": "§22 Compiler directives",
    "chapter-23": "§23 Modules and hierarchy",
    "chapter-24": "§24 Programs",
    "chapter-25": "§25 Interfaces",
    "chapter-26": "§26 Packages",
    "in-repo": "In-repo regression fixtures",
}

META_RE = re.compile(r"^\s*:([a-zA-Z0-9_-]+):\s*(.*)$")
ASSERT_LINE_RE = re.compile(r":assert:\s*(.+)$")


@dataclass
class TestSpec:
    """Parsed metadata and execution configuration for a single conformance test."""

    chapter: str
    rel_path: str
    abs_path: Path
    name: str
    description: str
    tags: list[str]
    test_types: list[str]
    should_fail: bool
    should_fail_because: str
    files: list[Path]
    incdirs: list[Path]
    defines: list[str]
    top_module: str
    mode: str  # "simulation", "preprocessing" or "check"
    uses_uvm: bool = False
    sim_input: Path | None = None
    seed_coverage: bool = False
    expected_markers: int | None = None
    require_uvm_summary: bool = False
    require_native_assertion: bool = False
    rejection_phase: str = "compile"
    expected_diagnostic: str = ""


@dataclass
class TestResult:
    """Structured outcome and evidence recorded for one executed conformance test."""

    chapter: str
    rel_path: str
    name: str
    mode: str
    should_fail: bool
    uses_uvm: bool
    status: str  # PASS, FAIL, CRASH, TIMEOUT
    returncode: int
    elapsed_ms: float
    reason: str = ""
    diagnostic: str = ""
    evidence: dict[str, Any] = field(default_factory=dict)


def _safe_eval_ast(node: ast.AST) -> Any:
    """Safely evaluate simple Python expressions used in sv-tests `:assert:` lines."""
    if isinstance(node, ast.Expression):
        return _safe_eval_ast(node.body)
    if isinstance(node, ast.Constant):
        return node.value
    if isinstance(node, ast.UnaryOp):
        operand = _safe_eval_ast(node.operand)
        if isinstance(node.op, ast.UAdd):
            return +operand
        if isinstance(node.op, ast.USub):
            return -operand
        if isinstance(node.op, ast.Not):
            return not operand
        if isinstance(node.op, ast.Invert):
            return ~operand
        raise ValueError(f"unsupported unary op: {type(node.op).__name__}")
    if isinstance(node, ast.BinOp):
        lhs = _safe_eval_ast(node.left)
        rhs = _safe_eval_ast(node.right)
        if isinstance(node.op, ast.Add):
            return lhs + rhs
        if isinstance(node.op, ast.Sub):
            return lhs - rhs
        if isinstance(node.op, ast.Mult):
            return lhs * rhs
        if isinstance(node.op, ast.Div):
            return lhs / rhs
        if isinstance(node.op, ast.FloorDiv):
            return lhs // rhs
        if isinstance(node.op, ast.Mod):
            return lhs % rhs
        if isinstance(node.op, ast.BitAnd):
            return lhs & rhs
        if isinstance(node.op, ast.BitOr):
            return lhs | rhs
        if isinstance(node.op, ast.BitXor):
            return lhs ^ rhs
        if isinstance(node.op, ast.LShift):
            return lhs << rhs
        if isinstance(node.op, ast.RShift):
            return lhs >> rhs
        raise ValueError(f"unsupported bin op: {type(node.op).__name__}")
    if isinstance(node, ast.BoolOp):
        vals = [_safe_eval_ast(v) for v in node.values]
        if isinstance(node.op, ast.And):
            return all(vals)
        if isinstance(node.op, ast.Or):
            return any(vals)
        raise ValueError(f"unsupported bool op: {type(node.op).__name__}")
    if isinstance(node, ast.Compare):
        left = _safe_eval_ast(node.left)
        for op, comp in zip(node.ops, node.comparators):
            right = _safe_eval_ast(comp)
            ok = False
            if isinstance(op, ast.Eq):
                ok = left == right
            elif isinstance(op, ast.NotEq):
                ok = left != right
            elif isinstance(op, ast.Lt):
                ok = left < right
            elif isinstance(op, ast.LtE):
                ok = left <= right
            elif isinstance(op, ast.Gt):
                ok = left > right
            elif isinstance(op, ast.GtE):
                ok = left >= right
            elif isinstance(op, ast.In):
                ok = left in right
            elif isinstance(op, ast.NotIn):
                ok = left not in right
            else:
                raise ValueError(f"unsupported compare op: {type(op).__name__}")
            if not ok:
                return False
            left = right
        return True
    if isinstance(node, ast.Tuple):
        return tuple(_safe_eval_ast(e) for e in node.elts)
    if isinstance(node, ast.List):
        return [_safe_eval_ast(e) for e in node.elts]
    if isinstance(node, ast.Call) and isinstance(node.func, ast.Name):
        fn = node.func.id
        args = [_safe_eval_ast(a) for a in node.args]
        if fn == "abs" and len(args) == 1:
            return abs(args[0])
        if fn == "int" and len(args) in (1, 2):
            return int(*args)
        if fn == "float" and len(args) == 1:
            return float(args[0])
        if fn == "str" and len(args) == 1:
            return str(args[0])
        if fn == "round" and len(args) in (1, 2):
            return round(*args)
        raise ValueError(f"unsupported call: {fn}")
    if isinstance(node, ast.Name):
        if node.id in ("True", "False", "None"):
            return {"True": True, "False": False, "None": None}[node.id]
        # Treat bare identifier tokens like `x` or `z` in `:assert:` as fail unless quoted.
        raise ValueError(f"unsupported name: {node.id}")
    raise ValueError(f"unsupported AST node: {type(node).__name__}")


def check_svtests_sim_log(stdout: str, expected: int | None = None) -> tuple[bool, str]:
    """Verify every `:assert:` line in simulation stdout evaluates truthy."""
    count = 0
    for raw_line in stdout.splitlines():
        m = ASSERT_LINE_RE.search(raw_line.strip())
        if not m:
            if ":assert:" in raw_line:
                return False, "empty :assert: expression"
            continue
        count += 1
        expr = m.group(1).strip()
        try:
            tree = ast.parse(expr, mode="eval")
            val = _safe_eval_ast(tree)
            if not bool(val):
                return False, f"sim assertion failed: :assert: {expr}"
        except Exception as exc:
            return False, f"sim assertion eval error ({exc}): :assert: {expr}"
    if expected is not None and count != expected:
        return False, f"expected {expected} :assert: marker(s), observed {count}"
    return True, ""


def chapter_sort_key(chapter: str) -> tuple[int, int, str]:
    """Return a numeric sort key ordering ``chapter-N`` folders before extras."""
    m = re.match(r"^chapter-(\d+)$", chapter)
    if m:
        return (0, int(m.group(1)), chapter)
    return (1, 9999, chapter)


def resolve_tests_root(sv_tests_dir: Path) -> Path | None:
    """Resolve the directory containing `chapter-*` folders."""
    if not sv_tests_dir.is_dir():
        return None
    # Direct chapter-* parent (e.g. .../sv-tests/tests or .../sv-tests/tests/chapters)
    if any(p.is_dir() and p.name.startswith("chapter-") for p in sv_tests_dir.iterdir()):
        return sv_tests_dir
    for sub in (sv_tests_dir / "tests", sv_tests_dir / "tests" / "chapters"):
        if sub.is_dir() and any(
            p.is_dir() and p.name.startswith("chapter-") for p in sub.iterdir()
        ):
            return sub
    return None


def parse_test_file(
    sv_file: Path, chapter: str, tests_root: Path, uvm_dir: Path | None
) -> TestSpec:
    """Parse ``sv-tests`` comment metadata and build a ``TestSpec`` for ``sv_file``."""
    meta: dict[str, str] = {}
    try:
        text = sv_file.read_text(encoding="utf-8", errors="replace")
    except OSError:
        text = ""

    for line in text.splitlines():
        m = META_RE.match(line)
        if not m:
            continue
        key = m.group(1).lower()
        val = m.group(2).strip()
        if key not in meta:
            meta[key] = val

    name = meta.get("name", sv_file.stem)
    description = meta.get("description", "")
    tags = meta.get("tags", "").split()
    test_types = meta.get("type", "parsing elaboration").split()
    should_fail_because = meta.get("should_fail_because", "")
    should_fail_flag = meta.get("should_fail", "1" if should_fail_because else "0")
    should_fail = (should_fail_flag == "1") or bool(should_fail_because)

    if "files" in meta and meta["files"]:
        files = [
            (tests_root / p).resolve() if not Path(p).is_absolute() else Path(p)
            for p in meta["files"].split()
        ]
    else:
        files = [sv_file.resolve()]

    if "incdirs" in meta and meta["incdirs"]:
        incdirs = [
            (tests_root / p).resolve() if not Path(p).is_absolute() else Path(p)
            for p in meta["incdirs"].split()
        ]
    else:
        incdirs = [sv_file.parent.resolve()]

    defines = meta.get("defines", "").split()
    top_module = meta.get("top_module", "")

    uses_uvm = ("uvm" in tags) or ("uvm-1.2" in tags)
    if uses_uvm and uvm_dir is not None and (uvm_dir / "uvm_pkg.sv").is_file():
        if uvm_dir not in incdirs:
            incdirs = [uvm_dir] + incdirs
        uvm_pkg = (uvm_dir / "uvm_pkg.sv").resolve()
        if uvm_pkg not in files:
            files = [uvm_pkg] + files

    if "simulation" in test_types:
        mode = "simulation"
    elif test_types == ["preprocessing"]:
        mode = "preprocessing"
    else:
        mode = "check"
    try:
        rel_path = str(sv_file.relative_to(tests_root))
    except ValueError:
        rel_path = sv_file.name

    # sv-tests primarily uses literal $display markers. Do not count comments or
    # failure-only branches. Dynamic tests can state their executed count explicitly.
    code = re.sub(r'//[^\n]*|/\*.*?\*/', '', text, flags=re.S)
    markers = re.findall(r'\$(?:display|write)\s*\(\s*"[^"\n]*:assert:\s*([^"\n]*)', code)
    expected = sum(not re.fullmatch(r"\s*\(?\s*False\s*\)?\s*", m) for m in markers)
    src_digest = hashlib.sha256(sv_file.read_bytes()).hexdigest()
    expected = verdict.MARKER_COUNTS.get(src_digest, expected or None)
    if "assert_count" in meta:
        expected = int(meta["assert_count"])
        if expected < 0:
            raise ValueError(f"negative :assert_count: for {rel_path}")
    return TestSpec(
        chapter=chapter,
        rel_path=rel_path,
        abs_path=sv_file.resolve(),
        name=name,
        description=description,
        tags=tags,
        test_types=test_types,
        should_fail=should_fail,
        should_fail_because=should_fail_because,
        files=files,
        incdirs=incdirs,
        defines=defines,
        top_module=top_module,
        mode=mode,
        uses_uvm=uses_uvm,
        expected_markers=expected,
        require_uvm_summary=uses_uvm and bool(re.search(r"\brun_test\s*\(", code)),
        require_native_assertion=bool(re.search(r"\bassert\s*(?:#0\s*|final\s*)?\(", code)),
        rejection_phase=meta.get("rejection_phase", "compile"),
        expected_diagnostic=meta.get("expected_diagnostic", ""),
    )


def discover_tests(
    tests_root: Path | None,
    in_repo_dir: Path | None,
    uvm_dir: Path | None,
    chapters_filter: set[str] | None,
    name_filter: str | None,
    smoke: bool,
    smoke_per_chapter: int,
) -> list[TestSpec]:
    """Discover and optionally filter/sample conformance tests across chapters."""
    specs: list[TestSpec] = []

    if tests_root is not None:
        chapter_dirs = sorted(
            [p for p in tests_root.iterdir() if p.is_dir() and p.name.startswith("chapter-")],
            key=lambda p: chapter_sort_key(p.name),
        )
        for ch_dir in chapter_dirs:
            chapter = ch_dir.name
            if chapters_filter and chapter not in chapters_filter:
                continue
            sv_files = sorted(ch_dir.rglob("*.sv"))
            ch_specs: list[TestSpec] = []
            for sv in sv_files:
                spec = parse_test_file(sv, chapter, tests_root, uvm_dir)
                if (
                    name_filter
                    and name_filter not in spec.rel_path
                    and name_filter not in spec.name
                ):
                    continue
                ch_specs.append(spec)
            if smoke and len(ch_specs) > smoke_per_chapter:
                # Deterministic stratified sample across chapter including should_fail & sim.
                picked: list[TestSpec] = []
                seen: set[str] = set()
                for pred in (
                    lambda s: s.should_fail,
                    lambda s: s.mode == "simulation" and not s.should_fail,
                    lambda s: s.mode == "check" and not s.should_fail,
                ):
                    for s in ch_specs:
                        if pred(s) and s.rel_path not in seen:
                            picked.append(s)
                            seen.add(s.rel_path)
                            break
                step = max(1, len(ch_specs) // max(1, smoke_per_chapter - len(picked)))
                for idx in range(0, len(ch_specs), step):
                    if len(picked) >= smoke_per_chapter:
                        break
                    s = ch_specs[idx]
                    if s.rel_path not in seen:
                        picked.append(s)
                        seen.add(s.rel_path)
                ch_specs = sorted(picked, key=lambda s: s.rel_path)
            specs.extend(ch_specs)

    include_in_repo = smoke or (tests_root is None) or (
        chapters_filter is not None and "in-repo" in chapters_filter
    )
    if include_in_repo and in_repo_dir is not None and in_repo_dir.is_dir():
        if not chapters_filter or "in-repo" in chapters_filter:
            for sv in sorted(in_repo_dir.rglob("*.sv")):
                spec = parse_test_file(sv, "in-repo", in_repo_dir, uvm_dir)
                if (
                    name_filter
                    and name_filter not in spec.rel_path
                    and name_filter not in spec.name
                ):
                    continue
                specs.append(spec)

    return specs


def first_diag_line(stdout: str, stderr: str) -> str:
    """Return the first actionable diagnostic line from combined tool output."""
    combined = (stderr or "") + "\n" + (stdout or "")
    fallback = ""
    for line in combined.splitlines():
        s = line.strip()
        if not s or re.fullmatch(r"UVM_(?:ERROR|FATAL)\s*:\s*0", s):
            continue
        if not fallback:
            fallback = s[:220]
        lower = s.lower()
        if lower.startswith("sv++: fail:") or any(
            keyword in lower for keyword in ("error", "fatal", "expected", "unsupported")
        ):
            return s[:220]
    return fallback


def normalize_error_bucket(diag: str, reason: str) -> str:
    """Normalize a diagnostic string into a deduplicated root-cause bucket label."""
    text = diag or reason
    if not text:
        return "unknown"
    # Strip file path & line:col prefix
    text = re.sub(r"^.*?:\d+(?::\d+)?:\s*", "", text)
    text = re.sub(r"^(error|fatal|warning)(\[[^\]]+\])?:\s*", "", text, flags=re.IGNORECASE)
    # Collapse quoted identifiers / literals so same root cause groups cleanly
    text = re.sub(r"'[^']*'", "'<tok>'", text)
    text = re.sub(r'"[^"]*"', '"<str>"', text)
    text = re.sub(r"\b\d+\b", "<N>", text)
    return text.strip()[:120] or "unknown"


def run_one_test(
    spec: TestSpec,
    svpp_bin: Path,
    timeout_s: float,
    sim_max_time: int,
) -> TestResult:
    """Execute one ``TestSpec`` against ``svpp_bin`` and classify its typed evidence."""
    cmd: list[str] = [str(svpp_bin)]
    if spec.mode != "simulation":
        cmd.append("check")
        if spec.mode == "preprocessing":
            cmd.append("--preprocess-only")
    else:
        cmd.extend(["--max-time", str(sim_max_time), "--strict-time-limit", "--json"])
    cmd.append("--diag-format=json")

    if spec.top_module:
        cmd.extend(["--top", spec.top_module])
    for inc in spec.incdirs:
        cmd.extend(["-I", str(inc)])
    for d in spec.defines:
        cmd.extend(["-D", d])
    for f in spec.files:
        cmd.append(str(f))

    t0 = time.monotonic()
    try:
        if spec.mode == "simulation":
            with tempfile.TemporaryDirectory(prefix="svpp_ieee_sim_") as sim_cwd:
                if spec.seed_coverage:
                    # The source loads a cumulative database. Require real output from
                    # this binary and an independently successful fixture simulation.
                    seed = Path(sim_cwd) / "seed.sv"
                    db = Path(sim_cwd) / "coverage.db"
                    seed.write_text("module seed; initial $finish; endmodule\n", encoding="utf-8")
                    setup = subprocess.run(
                        [svpp_bin, "--json", "--cov-out", db, seed], cwd=sim_cwd,
                        capture_output=True, text=True, timeout=timeout_s, check=False,
                    )
                    rc = setup.returncode
                    problem = verdict.run_error(verdict.read_payload(setup.stdout), "scalar")
                    if rc or problem or not db.is_file() or db.stat().st_size == 0:
                        detail = first_diag_line(setup.stdout, setup.stderr)
                        return TestResult(
                            chapter=spec.chapter, rel_path=spec.rel_path, name=spec.name,
                            mode=spec.mode, should_fail=spec.should_fail, uses_uvm=spec.uses_uvm,
                            status="CRASH" if rc < 0 or rc >= 126 else "FAIL", returncode=rc,
                            elapsed_ms=round((time.monotonic() - t0) * 1000.0, 2),
                            reason="coverage fixture setup failed",
                            diagnostic=(
                                (detail if rc else problem)
                                or "missing or empty coverage database"
                            ),
                            evidence={"stage": "seed_coverage"},
                        )
                if spec.sim_input is not None:
                    shutil.copyfile(spec.sim_input, Path(sim_cwd) / spec.sim_input.name)
                proc = subprocess.run(
                    cmd,
                    capture_output=True,
                    text=True,
                    timeout=timeout_s,
                    cwd=sim_cwd,
                    check=False,
                )
        else:
            proc = subprocess.run(
                cmd,
                capture_output=True,
                text=True,
                timeout=timeout_s,
                check=False,
            )
    except subprocess.TimeoutExpired:
        elapsed_ms = round((time.monotonic() - t0) * 1000.0, 2)
        return TestResult(
            chapter=spec.chapter,
            rel_path=spec.rel_path,
            name=spec.name,
            mode=spec.mode,
            should_fail=spec.should_fail,
            uses_uvm=spec.uses_uvm,
            status="TIMEOUT",
            returncode=-999,
            elapsed_ms=elapsed_ms,
            reason=f"timeout (>{timeout_s}s)",
            diagnostic="",
        )

    elapsed_ms = round((time.monotonic() - t0) * 1000.0, 2)
    rc = proc.returncode
    diag = first_diag_line(proc.stdout, proc.stderr)

    # Crash detection: POSIX negative signal or shell 126+ crash codes
    if rc < 0 or rc >= 126:
        return TestResult(
            chapter=spec.chapter,
            rel_path=spec.rel_path,
            name=spec.name,
            mode=spec.mode,
            should_fail=spec.should_fail,
            uses_uvm=spec.uses_uvm,
            status="CRASH",
            returncode=rc,
            elapsed_ms=elapsed_ms,
            reason=f"process crashed (rc={rc})",
            diagnostic=diag,
        )

    data = verdict.read_payload(proc.stdout)
    errors = verdict.compiler_errors(data)
    stdout = data.get("stdout", "")
    if not isinstance(stdout, str):
        stdout = ""
    evidence = {
        "source_sha256": hashlib.sha256(spec.abs_path.read_bytes()).hexdigest(),
        "input_sha256": [hashlib.sha256(f.read_bytes()).hexdigest() for f in spec.files],
        "schema": data.get("schema"),
        "backend": data.get("backend"),
        "verdict": data.get("verdict"),
        "stop_reason": data.get("stop_reason"),
        "assertions_passed": data.get("assertions_passed"),
        "assertions_failed": data.get("assertions_failed"),
        "first_assertion_failure": data.get("first_assertion_failure"),
        "markers": stdout.count(":assert:"),
        "expected_markers": spec.expected_markers,
        "transcript_sha256": hashlib.sha256(stdout.encode()).hexdigest(),
    }
    if errors:
        first = errors[0]
        diag = f"{first['code']}: {first['message']}"
        evidence["first_error"] = {k: first.get(k) for k in ("code", "message", "location")}
    elif data:
        diag = first_diag_line(stdout, proc.stderr)

    problem = ""
    if spec.should_fail:
        problem = verdict.rejection_error(spec, rc, data)
    elif rc:
        problem = f"non-zero exit (rc={rc})"
    elif spec.mode != "simulation":
        if errors != []:
            problem = "expected clean compiler diagnostics"
    else:
        problem = verdict.run_error(data, "scalar")
        if not problem and spec.require_native_assertion and not data["assertions_passed"]:
            problem = "no native assertion was observed"
        if not problem and spec.require_uvm_summary:
            for level in ("ERROR", "FATAL"):
                if re.findall(rf"^UVM_{level}\s*:\s*(\d+)\s*$", stdout, re.M) != ["0"]:
                    problem = f"expected one zero UVM_{level} report count"
                    break
        if not problem:
            _, problem = check_svtests_sim_log(stdout, spec.expected_markers)

    return TestResult(
        chapter=spec.chapter,
        rel_path=spec.rel_path,
        name=spec.name,
        mode=spec.mode,
        should_fail=spec.should_fail,
        uses_uvm=spec.uses_uvm,
        status="FAIL" if problem else "PASS",
        returncode=rc,
        elapsed_ms=elapsed_ms,
        reason=problem,
        diagnostic=(diag if (errors or rc) and diag else problem) if problem else "",
        evidence=evidence,
    )


def summarize_results(
    results: list[TestResult],
    svpp_bin: Path,
    sv_tests_dir: Path,
    wall_s: float,
    smoke: bool,
) -> dict[str, Any]:
    """Aggregate per-chapter totals, pass rates, and failure buckets into a JSON report."""
    by_ch: dict[str, list[TestResult]] = defaultdict(list)
    for r in results:
        by_ch[r.chapter].append(r)

    chapters_summary: dict[str, dict[str, Any]] = {}
    for ch in sorted(by_ch.keys(), key=chapter_sort_key):
        items = by_ch[ch]
        total = len(items)
        passed = sum(1 for x in items if x.status == "PASS")
        failed = sum(1 for x in items if x.status == "FAIL")
        crashed = sum(1 for x in items if x.status == "CRASH")
        timed_out = sum(1 for x in items if x.status == "TIMEOUT")
        sf_total = sum(1 for x in items if x.should_fail)
        sf_pass = sum(1 for x in items if x.should_fail and x.status == "PASS")
        sim_total = sum(1 for x in items if x.mode == "simulation")
        sim_pass = sum(1 for x in items if x.mode == "simulation" and x.status == "PASS")
        uvm_total = sum(1 for x in items if x.uses_uvm)
        uvm_pass = sum(1 for x in items if x.uses_uvm and x.status == "PASS")
        chapters_summary[ch] = {
            "title": IEEE_CHAPTER_TITLES.get(ch, ch),
            "total": total,
            "pass": passed,
            "fail": failed,
            "crash": crashed,
            "timeout": timed_out,
            "pass_rate_pct": round((100.0 * passed / total) if total else 0.0, 1),
            "should_fail_total": sf_total,
            "should_fail_pass": sf_pass,
            "sim_total": sim_total,
            "sim_pass": sim_pass,
            "uvm_total": uvm_total,
            "uvm_pass": uvm_pass,
        }

    total = len(results)
    passed = sum(1 for x in results if x.status == "PASS")
    failed = sum(1 for x in results if x.status == "FAIL")
    crashed = sum(1 for x in results if x.status == "CRASH")
    timed_out = sum(1 for x in results if x.status == "TIMEOUT")

    bucket_counts: Counter[str] = Counter()
    bucket_examples: dict[str, list[str]] = defaultdict(list)
    for r in results:
        if r.status != "PASS":
            if r.should_fail and r.returncode == 0:
                bucket_src = r.reason
            else:
                bucket_src = r.diagnostic or r.reason
            b = normalize_error_bucket(bucket_src, r.reason)
            bucket_counts[b] += 1
            if len(bucket_examples[b]) < 3:
                bucket_examples[b].append(r.rel_path)

    top_buckets = [
        {"bucket": b, "count": cnt, "examples": bucket_examples[b]}
        for b, cnt in bucket_counts.most_common(25)
    ]

    return {
        "schema": "svpp.ieee_conformance/1",
        "generated_utc": datetime.now(timezone.utc).strftime("%Y-%m-%dT%H:%M:%SZ"),
        "skipped": False,
        "smoke": smoke,
        "svpp_bin": str(svpp_bin),
        "sv_tests_dir": str(sv_tests_dir),
        "wall_seconds": round(wall_s, 2),
        "totals": {
            "total": total,
            "pass": passed,
            "fail": failed,
            "crash": crashed,
            "timeout": timed_out,
            "pass_rate_pct": round((100.0 * passed / total) if total else 0.0, 1),
            "non_uvm_total": sum(1 for x in results if not x.uses_uvm),
            "non_uvm_pass": sum(1 for x in results if not x.uses_uvm and x.status == "PASS"),
            "non_uvm_pass_rate_pct": round(
                (
                    100.0
                    * sum(1 for x in results if not x.uses_uvm and x.status == "PASS")
                    / max(1, sum(1 for x in results if not x.uses_uvm))
                ),
                1,
            ),
            "should_fail_total": sum(1 for x in results if x.should_fail),
            "should_fail_pass": sum(1 for x in results if x.should_fail and x.status == "PASS"),
            "sim_total": sum(1 for x in results if x.mode == "simulation"),
            "sim_pass": sum(1 for x in results if x.mode == "simulation" and x.status == "PASS"),
        },
        "chapters": chapters_summary,
        "results": [asdict(r) for r in results],
        "svpp_sha256": hashlib.sha256(svpp_bin.read_bytes()).hexdigest(),
        "top_failure_buckets": top_buckets,
        "failures": [
            {
                "chapter": r.chapter,
                "path": r.rel_path,
                "name": r.name,
                "mode": r.mode,
                "should_fail": r.should_fail,
                "uses_uvm": r.uses_uvm,
                "status": r.status,
                "rc": r.returncode,
                "reason": r.reason,
                "diagnostic": r.diagnostic,
            }
            for r in results
            if r.status != "PASS"
        ],
    }


def render_markdown_scoreboard(
    report: dict[str, Any], baseline: dict[str, Any] | None = None
) -> str:
    """Render the IEEE 1800 conformance summary report as a Markdown scoreboard."""
    t = report["totals"]
    mode_label = "smoke" if report["smoke"] else "full chapter suite"
    lines: list[str] = [
        "# sv++ IEEE 1800-2023 Clause-by-Clause Conformance Scoreboard",
        "",
        "Automated, zero-download conformance report executed against the local read-only",
        "[SymbiFlow `sv-tests`](https://github.com/chipsalliance/sv-tests) IEEE 1800 chapter suite",
        "(chapters 5–26) via `scripts/ieee_conformance.py`.",
        "",
        (
            "**Control suite with reviewed fixture changes**"
            if "reviewed_fixtures" in report
            else "**Original fixtures**"
        ),
        "",
        "## Summary",
        "",
        f"- **Generated (UTC):** `{report['generated_utc']}`",
        f"- **Mode:** `{mode_label}` (`{report['wall_seconds']}s` wall-clock)",
        f"- **Overall Pass Rate:** **{t['pass']} / {t['total']} ({t['pass_rate_pct']}%)**",
        f"- **Non-UVM Chapter Pass Rate:** **{t['non_uvm_pass']} / {t['non_uvm_total']} "
        f"({t['non_uvm_pass_rate_pct']}%)**",
        f"- **Simulation Tests (`:type: ... simulation`):** **{t['sim_pass']} / "
        f"{t['sim_total']}** (verified with `:assert:` log checking)",
        f"- **Negative Tests (`:should_fail:` / `:should_fail_because:`):** "
        f"**{t['should_fail_pass']} / {t['should_fail_total']}**",
        f"- **Crashes (signals / aborts):** **{t['crash']}** (target: `0`)",
        f"- **Timeouts / Hangs:** **{t['timeout']}** (target: `0`)",
        "",
    ]

    if baseline is not None and "totals" in baseline:
        bt = baseline["totals"]
        delta_pass = t["pass"] - bt["pass"]
        delta_pct = round(t["pass_rate_pct"] - bt["pass_rate_pct"], 1)
        sign = "+" if delta_pass >= 0 else ""
        pct_sign = "+" if delta_pct >= 0 else ""
        lines.extend(
            [
                "### Track 3 Improvement (Before → After)",
                "",
                f"- **Overall:** `{bt['pass']}/{bt['total']} ({bt['pass_rate_pct']}%)` → "
                f"**`{t['pass']}/{t['total']} ({t['pass_rate_pct']}%)`** "
                f"(`{sign}{delta_pass}` tests, `{pct_sign}{delta_pct} pp`)",
                f"- **Crashes:** `{bt['crash']}` → **`{t['crash']}`** | "
                f"**Timeouts:** `{bt['timeout']}` → **`{t['timeout']}`**",
                "",
            ]
        )

    lines.append("## Clause-by-Clause Breakdown")
    lines.append("")

    if baseline is not None and "chapters" in baseline:
        lines.append(
            "| Chapter | IEEE 1800 Clause | Baseline | After | Delta | "
            "Sim Pass | Should-Fail | Crash | Timeout |"
        )
        lines.append("| :--- | :--- | ---: | ---: | ---: | ---: | ---: | ---: | ---: |")
        b_chs = baseline["chapters"]
        for ch, stats in report["chapters"].items():
            b = b_chs.get(ch)
            if b:
                b_str = f"{b['pass']}/{b['total']} ({b['pass_rate_pct']}%)"
                d = stats["pass"] - b["pass"]
                d_str = f"{'+' if d > 0 else ''}{d}"
            else:
                b_str = "—"
                d_str = "—"
            a_str = f"**{stats['pass']}/{stats['total']} ({stats['pass_rate_pct']}%)**"
            sim_str = f"{stats['sim_pass']}/{stats['sim_total']}" if stats["sim_total"] else "—"
            sf_str = (
                f"{stats['should_fail_pass']}/{stats['should_fail_total']}"
                if stats["should_fail_total"]
                else "—"
            )
            lines.append(
                f"| `{ch}` | {stats['title']} | {b_str} | {a_str} | {d_str} | "
                f"{sim_str} | {sf_str} | {stats['crash']} | {stats['timeout']} |"
            )
        bt = baseline["totals"]
        d_tot = t["pass"] - bt["pass"]
        lines.append(
            f"| **Total** | **All Chapters** | "
            f"**{bt['pass']}/{bt['total']} ({bt['pass_rate_pct']}%)** | "
            f"**{t['pass']}/{t['total']} ({t['pass_rate_pct']}%)** | "
            f"**{'+' if d_tot > 0 else ''}{d_tot}** | "
            f"**{t['sim_pass']}/{t['sim_total']}** | "
            f"**{t['should_fail_pass']}/{t['should_fail_total']}** | "
            f"**{t['crash']}** | **{t['timeout']}** |"
        )
    else:
        lines.append(
            "| Chapter | IEEE 1800 Clause | Pass | Fail | Pass Rate | "
            "Sim Pass | Should-Fail | Crash | Timeout |"
        )
        lines.append("| :--- | :--- | ---: | ---: | ---: | ---: | ---: | ---: | ---: |")
        for ch, stats in report["chapters"].items():
            sim_str = f"{stats['sim_pass']}/{stats['sim_total']}" if stats["sim_total"] else "—"
            sf_str = (
                f"{stats['should_fail_pass']}/{stats['should_fail_total']}"
                if stats["should_fail_total"]
                else "—"
            )
            lines.append(
                f"| `{ch}` | {stats['title']} | {stats['pass']} | {stats['fail']} | "
                f"**{stats['pass_rate_pct']}%** | {sim_str} | {sf_str} | "
                f"{stats['crash']} | {stats['timeout']} |"
            )
        lines.append(
            f"| **Total** | **All Chapters** | **{t['pass']}** | **{t['fail']}** | "
            f"**{t['pass_rate_pct']}%** | **{t['sim_pass']}/{t['sim_total']}** | "
            f"**{t['should_fail_pass']}/{t['should_fail_total']}** | "
            f"**{t['crash']}** | **{t['timeout']}** |"
        )

    lines.extend(
        [
            "",
            "## Methodology & Honesty Rules",
            "",
            "1. **Zero skipped hard cases:** Every `.sv` test across `chapter-5` through "
            "`chapter-26` in the local `sv-tests` corpus is executed and counted.",
            "2. **Execution modes:** Tests whose `:type:` includes `simulation` require a "
            "completed structured outcome and validate expected log markers. Preprocessing-only "
            "tests use `sv++ check --preprocess-only`. Parsing and elaboration tests use "
            "`sv++ check`.",
            "3. **Negative tests:** Tests tagged `:should_fail: 1` or `:should_fail_because:` "
            "require a structured error at the expected phase (compile by default). A log "
            "comparison alone cannot establish rejection.",
            "4. **UVM-tagged tests:** Chapter 16 and Chapter 18 include 92 tests tagged "
            "`:tags: ... uvm`; these are run against `sv++`'s built-in `share/uvm/uvm_pkg.sv` "
            "(`-I share/uvm`). Both overall and non-UVM pass rates are reported above.",
            "5. **Zero-crash / zero-hang invariant:** Any signal termination (`rc < 0` or "
            "`rc >= 126`) is counted as `CRASH`; any wall-clock expiration is counted as "
            "`TIMEOUT` and fails the harness exit status.",
            "",
            "## Remaining Top Failure Buckets",
            "",
            "| Count | Normalized Diagnostic / Reason | Example Tests |",
            "| ---: | :--- | :--- |",
        ]
    )

    for b in report.get("top_failure_buckets", [])[:15]:
        bucket_esc = b["bucket"].replace("|", "\\|").replace("`", "'")
        ex_str = ", ".join(f"`{e}`" for e in b["examples"])
        lines.append(f"| {b['count']} | `{bucket_esc}` | {ex_str} |")

    lines.append("")
    return "\n".join(lines)


def main() -> int:
    """CLI entry point for the IEEE 1800 conformance harness and scoreboard."""
    repo_root = Path(__file__).resolve().parent.parent
    parser = argparse.ArgumentParser(
        description="sv++ IEEE 1800-2023 clause-by-clause conformance harness against sv-tests"
    )
    parser.add_argument(
        "--svpp",
        type=Path,
        default=repo_root / "out" / "build" / "dev" / "apps" / "svpp" / "sv++",
        help="Path to sv++ binary",
    )
    parser.add_argument(
        "--sv-tests-dir",
        type=Path,
        default=DEFAULT_SV_TESTS_DIR,
        help="Path to read-only sv-tests repo (or its tests/ directory)",
    )
    parser.add_argument(
        "--in-repo-dir",
        type=Path,
        default=repo_root / "tests" / "compliance" / "svtests_regressions",
        help="Optional in-repo regression fixtures directory",
    )
    parser.add_argument(
        "--jobs",
        type=int,
        default=min(max(os.cpu_count() or 4, 2), 12),
        help="Parallel worker pool size",
    )
    parser.add_argument(
        "--timeout",
        type=float,
        default=8.0,
        help="Per-test wall-clock timeout in seconds",
    )
    parser.add_argument(
        "--max-time",
        type=int,
        default=100000,
        help="Simulation --max-time cap for simulation tests",
    )
    parser.add_argument(
        "--smoke",
        action="store_true",
        help="Run fast stratified subset across all chapters + in-repo regressions",
    )
    parser.add_argument(
        "--smoke-per-chapter",
        type=int,
        default=6,
        help="Maximum tests per chapter in --smoke mode",
    )
    parser.add_argument(
        "--chapter",
        action="append",
        default=[],
        help="Restrict to specific chapter(s), e.g. --chapter chapter-5",
    )
    parser.add_argument(
        "--filter",
        type=str,
        default=None,
        help="Substring filter on test path or name",
    )
    parser.add_argument(
        "--write-scoreboard",
        type=Path,
        default=None,
        help="Write Markdown scoreboard to this path",
    )
    parser.add_argument(
        "--json",
        type=Path,
        default=None,
        help="Write structured JSON scoreboard to this path",
    )
    parser.add_argument(
        "--baseline-json",
        type=Path,
        default=None,
        help="Optional baseline JSON scoreboard to render Before -> After deltas in Markdown",
    )
    parser.add_argument(
        "--dump-failures",
        type=int,
        default=0,
        help="Print up to N individual failing tests to stderr",
    )
    parser.add_argument(
        "--reviewed-fixtures",
        action="store_true",
        help="Run an explicitly labeled control suite with reviewed temporary fixture corrections",
    )
    args = parser.parse_args()
    args.svpp = args.svpp.resolve()

    if not args.svpp.is_file():
        print(f"ERROR: sv++ binary not found at {args.svpp}", file=sys.stderr)
        return 2

    tests_root = resolve_tests_root(args.sv_tests_dir)
    uvm_dir = repo_root / "share" / "uvm"
    if not uvm_dir.is_dir():
        uvm_dir = None

    if args.reviewed_fixtures and tests_root is None:
        parser.error("--reviewed-fixtures requires an external corpus")
    has_in_repo = args.in_repo_dir.is_dir() and any(args.in_repo_dir.rglob("*.sv"))
    local_only = args.smoke or args.chapter == ["in-repo"]
    if tests_root is None and not (has_in_repo and local_only):
        skipped_payload = {
            "schema": "svpp.ieee_conformance/1",
            "skipped": True,
            "reason": f"external sv-tests corpus not found at {args.sv_tests_dir}",
            "totals": {"total": 0, "pass": 0, "fail": 0, "crash": 0, "timeout": 0},
        }
        print(
            f"SKIPPED: external sv-tests corpus not found at {args.sv_tests_dir}",
            file=sys.stdout,
        )
        if args.json is not None:
            args.json.parent.mkdir(parents=True, exist_ok=True)
            args.json.write_text(json.dumps(skipped_payload, indent=2) + "\n", encoding="utf-8")
        return 2

    chapters_filter = set(args.chapter) if args.chapter else None
    specs = discover_tests(
        tests_root=tests_root,
        in_repo_dir=args.in_repo_dir if has_in_repo else None,
        uvm_dir=uvm_dir,
        chapters_filter=chapters_filter,
        name_filter=args.filter,
        smoke=args.smoke,
        smoke_per_chapter=args.smoke_per_chapter,
    )

    if not specs:
        parser.error("no tests match the requested selection")
    missing = (chapters_filter or set()) - {s.chapter for s in specs}
    if missing:
        parser.error("no tests selected for chapter(s): " + ", ".join(sorted(missing)))
    if len({(s.chapter, s.rel_path) for s in specs}) != len(specs):
        parser.error("duplicate case identity in selection")

    t0 = time.monotonic()
    results: list[TestResult] = []
    corrections = {}
    with tempfile.TemporaryDirectory(prefix="svpp_ieee_review_") as work:
        if args.reviewed_fixtures:
            if __package__:
                from .ieee_review import prepare
            else:
                from ieee_review import prepare
            try:
                corrections = prepare(specs, Path(work))
            except (OSError, ValueError, subprocess.SubprocessError) as exc:
                parser.error(str(exc))
        with concurrent.futures.ThreadPoolExecutor(max_workers=max(1, args.jobs)) as pool:
            futs = [
                pool.submit(run_one_test, spec, args.svpp, args.timeout, args.max_time)
                for spec in specs
            ]
            for fut in concurrent.futures.as_completed(futs):
                results.append(fut.result())

    results.sort(key=lambda r: (chapter_sort_key(r.chapter), r.rel_path))
    wall_s = time.monotonic() - t0

    report = summarize_results(
        results=results,
        svpp_bin=args.svpp,
        sv_tests_dir=args.sv_tests_dir,
        wall_s=wall_s,
        smoke=args.smoke,
    )

    if args.reviewed_fixtures:
        report["reviewed_fixtures"] = corrections

    baseline: dict[str, Any] | None = None
    if args.baseline_json is not None and args.baseline_json.is_file():
        baseline = json.loads(args.baseline_json.read_text(encoding="utf-8"))
        report["baseline_totals"] = baseline.get("totals")
        report["baseline_chapters"] = baseline.get("chapters")

    if args.json is not None:
        args.json.parent.mkdir(parents=True, exist_ok=True)
        args.json.write_text(json.dumps(report, indent=2) + "\n", encoding="utf-8")

    if args.write_scoreboard is not None:
        args.write_scoreboard.parent.mkdir(parents=True, exist_ok=True)
        md = render_markdown_scoreboard(report, baseline)
        args.write_scoreboard.write_text(md, encoding="utf-8")

    tot = report["totals"]
    if args.reviewed_fixtures:
        print(f"CONTROL SUITE with {len(corrections)} reviewed fixtures")
    print(
        f"IEEE 1800 Conformance ({'smoke' if args.smoke else 'full'}): "
        f"{tot['pass']}/{tot['total']} PASS ({tot['pass_rate_pct']}%) | "
        f"non-UVM: {tot['non_uvm_pass']}/{tot['non_uvm_total']} "
        f"({tot['non_uvm_pass_rate_pct']}%) | "
        f"FAIL={tot['fail']} CRASH={tot['crash']} TIMEOUT={tot['timeout']} "
        f"({report['wall_seconds']}s)"
    )
    for ch, stats in report["chapters"].items():
        print(
            f"  {ch:12s} {stats['pass']:3d}/{stats['total']:3d} "
            f"({stats['pass_rate_pct']:5.1f}%) "
            f"sim={stats['sim_pass']}/{stats['sim_total']} "
            f"sf={stats['should_fail_pass']}/{stats['should_fail_total']} "
            f"crash={stats['crash']} timeout={stats['timeout']}"
        )

    if args.dump_failures > 0:
        print("\nTop failure buckets:", file=sys.stderr)
        for b in report["top_failure_buckets"][:20]:
            print(f"  [{b['count']:3d}] {b['bucket']}  (e.g. {b['examples'][0]})", file=sys.stderr)
        print(f"\nFirst {args.dump_failures} failures:", file=sys.stderr)
        for f in report["failures"][: args.dump_failures]:
            print(
                f"  [{f['status']}] {f['path']} "
                f"(mode={f['mode']}, sf={f['should_fail']}, rc={f['rc']}): "
                f"{f['reason']} | {f['diagnostic']}",
                file=sys.stderr,
            )

    return int(tot["pass"] != tot["total"])


if __name__ == "__main__":
    sys.exit(main())
