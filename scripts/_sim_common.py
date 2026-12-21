"""Shared simulation and differential-oracle helpers for SV++ harness scripts."""

from __future__ import annotations

import difflib
import json
import re
import subprocess
import time
from collections.abc import Callable, Sequence
from pathlib import Path
from typing import Any

_IVERILOG_FINISH_RE = re.compile(r"^.*:\d+: \$finish called at \d+")
_VERILATOR_FINISH_RE = re.compile(r"^- .*:\d+: Verilog \$finish$")

_BASE_VERILATOR_FLAGS: tuple[str, ...] = (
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
)


def normalize_transcript(text: str) -> str:
    """Strip trailing spaces per line and outer whitespace from a simulator transcript."""
    return "\n".join(ln.rstrip() for ln in text.splitlines()).strip()


def unified_diff_snippet(
    lhs_label: str,
    lhs: str,
    rhs_label: str,
    rhs: str,
    max_lines: int = 40,
) -> str:
    """Return a bounded unified diff snippet comparing two transcripts."""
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


def run_svpp(
    svpp_bin: Path,
    sv_files: Path | Sequence[Path],
    backend: str,
    threads: int | None,
    *,
    extra_args: Sequence[str] = (),
    inc_dirs: Sequence[Path] = (),
    defines: Sequence[str] = (),
    top: str | None = None,
    cwd: Path | None = None,
    timeout: float | None = 30,
    parse_payload: Callable[[str, str], dict[str, Any]] | None = None,
    runner: Callable[..., subprocess.CompletedProcess[str]] | None = None,
) -> dict[str, Any]:
    """Execute ``sv++`` in JSON mode and return the parsed payload with timing metadata."""
    files = [sv_files] if isinstance(sv_files, Path) else list(sv_files)
    cmd = [str(svpp_bin), "--json", "--backend", backend, *extra_args]
    if top:
        cmd.extend(["--top", top])
    if threads is not None and backend == "parallel":
        cmd.extend(["--threads", str(threads)])
    for inc in inc_dirs:
        cmd.extend(["-I", str(inc)])
    for define in defines:
        cmd.extend(["-D", define])
    for src in files:
        cmd.append(src.name if cwd is not None and src.parent == cwd else str(src))

    run_fn = runner or subprocess.run
    run_kwargs: dict[str, Any] = {"capture_output": True, "text": True, "check": False}
    if cwd is not None:
        run_kwargs["cwd"] = cwd
    if timeout is not None:
        run_kwargs["timeout"] = timeout

    t0 = time.monotonic()
    try:
        proc = run_fn(cmd, **run_kwargs)
    except subprocess.TimeoutExpired:
        return {
            "schema": "svpp.raw/1",
            "returncode": -1,
            "elapsed_ms": round((time.monotonic() - t0) * 1000.0, 2),
            "stdout": "",
            "stderr": f"sv++ ({backend}) timed out after {timeout}s",
        }
    elapsed_ms = round((time.monotonic() - t0) * 1000.0, 2)
    if parse_payload is not None:
        payload = parse_payload(proc.stdout, proc.stderr)
    else:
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
    iverilog_bin: Path,
    vvp_bin: Path,
    sv_file: Path,
    tmp_dir: Path,
    *,
    timeout: float = 30,
) -> tuple[str | None, str | None]:
    """Compile and run a SystemVerilog fixture with ``iverilog -g2012`` and ``vvp``."""
    out_vvp = tmp_dir / f"{sv_file.stem}.vvp"
    try:
        comp = subprocess.run(
            [str(iverilog_bin), "-g2012", "-o", str(out_vvp), str(sv_file)],
            capture_output=True,
            text=True,
            timeout=timeout,
            check=False,
        )
    except subprocess.TimeoutExpired:
        return None, f"iverilog compile timed out after {timeout}s"
    if comp.returncode != 0:
        detail = (comp.stderr or comp.stdout).strip()[:400]
        return None, f"iverilog compile failed (rc={comp.returncode}): {detail}"

    try:
        sim = subprocess.run(
            [str(vvp_bin), str(out_vvp)],
            capture_output=True,
            text=True,
            timeout=timeout,
            check=False,
        )
    except subprocess.TimeoutExpired:
        return None, f"vvp timed out after {timeout}s"
    if sim.returncode != 0:
        detail = (sim.stderr or sim.stdout).strip()[:400]
        return None, f"vvp failed (rc={sim.returncode}): {detail}"

    lines = [ln for ln in sim.stdout.splitlines() if not _IVERILOG_FINISH_RE.match(ln)]
    return normalize_transcript("\n".join(lines)), None


def run_verilator_timed(
    verilator_bin: Path,
    sv_files: Path | Sequence[Path],
    tmp_dir: Path,
    *,
    tag: str | None = None,
    inc_dirs: Sequence[Path] = (),
    defines: Sequence[str] = (),
    top: str | None = None,
    extra_flags: Sequence[str] = (),
    compile_timeout: float = 60,
    sim_timeout: float = 30,
) -> tuple[str | None, str | None, float]:
    """Compile and run SystemVerilog sources with Verilator and return elapsed milliseconds."""
    files = [sv_files] if isinstance(sv_files, Path) else list(sv_files)
    obj_tag = tag or files[0].stem
    obj_dir = tmp_dir / f"vlt_{obj_tag}"
    cmd = [
        str(verilator_bin),
        *_BASE_VERILATOR_FLAGS,
        *extra_flags,
    ]
    if top:
        cmd.extend(["--top-module", top])
    cmd.extend(["-Mdir", str(obj_dir), "-o", "Vsim"])
    for inc in inc_dirs:
        cmd.append(f"-I{inc}")
    for define in defines:
        cmd.append(f"-D{define}")
    cmd.extend(str(src) for src in files)

    t0 = time.monotonic()
    try:
        comp = subprocess.run(
            cmd,
            capture_output=True,
            text=True,
            timeout=compile_timeout,
            check=False,
        )
    except subprocess.TimeoutExpired:
        elapsed_ms = round((time.monotonic() - t0) * 1000.0, 2)
        return None, f"verilator compile timed out after {compile_timeout}s", elapsed_ms
    if comp.returncode != 0:
        detail = (comp.stderr or comp.stdout).strip()[:500]
        elapsed_ms = round((time.monotonic() - t0) * 1000.0, 2)
        return None, f"verilator compile failed (rc={comp.returncode}): {detail}", elapsed_ms

    sim_bin = obj_dir / "Vsim"
    if not sim_bin.is_file():
        elapsed_ms = round((time.monotonic() - t0) * 1000.0, 2)
        return None, f"verilator binary missing at {sim_bin}", elapsed_ms

    try:
        sim = subprocess.run(
            [str(sim_bin)],
            capture_output=True,
            text=True,
            timeout=sim_timeout,
            check=False,
        )
    except subprocess.TimeoutExpired:
        elapsed_ms = round((time.monotonic() - t0) * 1000.0, 2)
        return None, f"verilator sim timed out after {sim_timeout}s", elapsed_ms
    elapsed_ms = round((time.monotonic() - t0) * 1000.0, 2)
    if sim.returncode != 0:
        detail = (sim.stderr or sim.stdout).strip()[:500]
        return None, f"verilator sim failed (rc={sim.returncode}): {detail}", elapsed_ms

    lines = [
        ln
        for ln in sim.stdout.splitlines()
        if not _VERILATOR_FINISH_RE.match(ln)
        and not ln.startswith("- S i m u l a t i o n")
        and not ln.startswith("- Verilator: ")
    ]
    return normalize_transcript("\n".join(lines)), None, elapsed_ms


def run_verilator(
    verilator_bin: Path,
    sv_file: Path,
    tmp_dir: Path,
    *,
    extra_flags: Sequence[str] = (),
    compile_timeout: float = 60,
    sim_timeout: float = 30,
) -> tuple[str | None, str | None]:
    """Compile and run a single SystemVerilog fixture with Verilator."""
    out, err, _ = run_verilator_timed(
        verilator_bin,
        sv_file,
        tmp_dir,
        extra_flags=extra_flags,
        compile_timeout=compile_timeout,
        sim_timeout=sim_timeout,
    )
    return out, err


def run_insim_with_warnings(
    insim_bin: Path,
    sv_file: Path,
    *,
    cwd: Path | None = None,
    timeout: float | None = 30,
) -> tuple[str | None, list[str], str | None]:
    """Run ``insim`` on a SystemVerilog fixture, returning transcript, warnings, and error."""
    src_arg = sv_file.name if cwd is not None and sv_file.parent == cwd else str(sv_file)
    run_kwargs: dict[str, Any] = {"capture_output": True, "text": True, "check": False}
    if cwd is not None:
        run_kwargs["cwd"] = cwd
    if timeout is not None:
        run_kwargs["timeout"] = timeout
    try:
        proc = subprocess.run([str(insim_bin), src_arg, "--no-cache"], **run_kwargs)
    except subprocess.TimeoutExpired:
        return None, [], f"insim timed out after {timeout}s"

    warnings = [
        ln
        for ln in (proc.stdout.splitlines() + proc.stderr.splitlines())
        if "[insim][warning]" in ln
    ]
    if proc.returncode != 0:
        detail = (proc.stderr or proc.stdout or "").strip()
        err = f"insim exited with code {proc.returncode}" + (f": {detail[:400]}" if detail else "")
        return None, warnings, err

    lines = [
        ln
        for ln in proc.stdout.splitlines()
        if not ln.startswith("=== insim ")
        and not ln.startswith("git ")
        and not ln.startswith("Simulation finished at time ")
    ]
    return normalize_transcript("\n".join(lines)), warnings, None


def run_insim(
    insim_bin: Path,
    sv_file: Path,
    *,
    timeout: float = 30,
) -> tuple[str | None, str | None]:
    """Run ``insim`` on a SystemVerilog fixture and return the normalized transcript."""
    out, _, err = run_insim_with_warnings(insim_bin, sv_file, timeout=timeout)
    return out, err
