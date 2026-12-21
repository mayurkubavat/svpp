#!/usr/bin/env python3
"""Documentation, policy, API freshness, script lint, and Zensical portal gate for SV++.

Checks executed:
  1. Relative-link validator over ``README.md`` and active ``docs/**/*.md`` (excluding
     ``docs/archive/`` and fenced code blocks).
  2. ``zensical.toml`` navigation completeness validator (every nav target exists and every
     active ``docs/**/*.md`` page appears in ``nav``).
  3. Copy & naming policy check on ``README.md`` and active ``docs/`` (bans ``SV++ Studio`` /
     ``SVL Studio`` in user-facing prose, banned third-party EDA/waveform tool names outside
     CLI flag/code blocks, and LLM-sheen filler phrases).
  4. Optional ``scripts/gen_api_docs.py --bin <svpp> --check`` freshness check.
  5. Optional Doxygen public (``docs/api/Doxyfile``) and internals
     (``docs/api/Doxyfile.internals``) builds, cleaning ``out/docs/doxygen/`` afterward.
  6. ``ruff check --select D,E,F scripts/``.
  7. Optional workbench TypeScript typecheck (``npx --prefix apps/svpp-studio tsc --noEmit``).
  8. ``zensical build --clean --strict`` in an isolated temporary directory staging ``docs/``
     (excluding ``docs/archive/``) and ``zensical.toml``.
"""

from __future__ import annotations

import argparse
import re
import shutil
import subprocess
import sys
import tempfile
import tomllib
from pathlib import Path
from typing import Any

ROOT = Path(__file__).resolve().parent.parent
DOCS_DIR = ROOT / "docs"
ARCHIVE_DIR = DOCS_DIR / "archive"

_FENCE_RE = re.compile(r"^\s*(`{3,}|~{3,})")
_LINK_RE = re.compile(r"!?\[[^\]]*\]\(([^)]+)\)")
_INLINE_CODE_RE = re.compile(r"`[^`]*`")

_POLICY_PATTERNS: tuple[tuple[str, re.Pattern[str]], ...] = (
    ("banned brand 'SV++ Studio'", re.compile(r"\bSV\+\+\s+Studio\b", re.IGNORECASE)),
    ("banned legacy brand 'SVL Studio'", re.compile(r"\bSVL\s+Studio\b", re.IGNORECASE)),
    (
        "banned third-party EDA/waveform tool name",
        re.compile(
            r"\b(?:Verdi|SimVision|VCS|Xcelium|Questa|ModelSim|GTKWave|Surfer|"
            r"Vivado|SpyGlass|JasperGold|VC\s+Formal|Verilator|Icarus\s+Verilog)\b",
            re.IGNORECASE,
        ),
    ),
    (
        "LLM-sheen filler phrase",
        re.compile(r"\b(?:clean-room|engineered\s+for|powered\s+by)\b", re.IGNORECASE),
    ),
)


def iter_active_docs() -> list[Path]:
    """Return ``README.md`` plus all active Markdown files under ``docs/``."""
    docs: list[Path] = []
    readme = ROOT / "README.md"
    if readme.is_file():
        docs.append(readme)
    for md in sorted(DOCS_DIR.rglob("*.md")):
        if ARCHIVE_DIR in md.parents:
            continue
        docs.append(md)
    return docs


def strip_fenced_blocks(text: str) -> list[tuple[int, str]]:
    """Return ``(1-based line_no, line)`` pairs excluding Markdown fenced code blocks."""
    out: list[tuple[int, str]] = []
    in_fence = False
    fence_char = ""
    fence_len = 0
    for lineno, line in enumerate(text.splitlines(), 1):
        m = _FENCE_RE.match(line)
        if m:
            marker = m.group(1)
            if not in_fence:
                in_fence = True
                fence_char = marker[0]
                fence_len = len(marker)
                continue
            if marker[0] == fence_char and len(marker) >= fence_len:
                in_fence = False
                continue
        if not in_fence:
            out.append((lineno, line))
    return out


def check_relative_links(files: list[Path]) -> list[str]:
    """Validate that every relative Markdown link in ``files`` resolves to an existing path."""
    errors: list[str] = []
    for md in files:
        rel_md = md.relative_to(ROOT)
        for lineno, line in strip_fenced_blocks(md.read_text(encoding="utf-8")):
            scrubbed = _INLINE_CODE_RE.sub("", line)
            for match in _LINK_RE.finditer(scrubbed):
                raw_target = match.group(1).strip()
                if not raw_target or raw_target.startswith("#"):
                    continue
                if raw_target.startswith(("http://", "https://", "mailto:", "svpp://")):
                    continue
                # Strip optional Markdown title and fragment anchor.
                target_path = raw_target.split()[0].split("#", 1)[0]
                if not target_path:
                    continue
                resolved = (md.parent / target_path).resolve()
                if not resolved.exists():
                    errors.append(
                        f"{rel_md}:{lineno}: broken relative link '{raw_target}' "
                        f"(resolved: {resolved})"
                    )
    return errors


def _collect_nav_targets(node: Any, targets: list[str]) -> None:
    """Recursively collect Markdown paths from a Zensical ``nav`` structure."""
    if isinstance(node, str):
        targets.append(node)
    elif isinstance(node, list):
        for item in node:
            _collect_nav_targets(item, targets)
    elif isinstance(node, dict):
        for val in node.values():
            _collect_nav_targets(val, targets)


def check_zensical_nav() -> list[str]:
    """Verify ``zensical.toml`` nav entries exist and cover all active ``docs/**/*.md`` files."""
    errors: list[str] = []
    config_path = ROOT / "zensical.toml"
    if not config_path.is_file():
        return ["missing root zensical.toml"]
    data = tomllib.loads(config_path.read_text(encoding="utf-8"))
    nav = data.get("project", {}).get("nav", [])
    nav_targets: list[str] = []
    _collect_nav_targets(nav, nav_targets)
    if not nav_targets:
        return ["zensical.toml: project.nav is empty"]

    seen: set[str] = set()
    for target in nav_targets:
        if target in seen:
            errors.append(f"zensical.toml: duplicate nav entry '{target}'")
        seen.add(target)
        full = DOCS_DIR / target
        if not full.is_file():
            errors.append(f"zensical.toml: nav entry '{target}' does not exist under docs/")

    active_rel = {
        str(md.relative_to(DOCS_DIR))
        for md in sorted(DOCS_DIR.rglob("*.md"))
        if ARCHIVE_DIR not in md.parents
    }
    for missing in sorted(active_rel - seen):
        errors.append(f"zensical.toml: active doc 'docs/{missing}' is missing from project.nav")
    return errors


def check_policy(files: list[Path]) -> list[str]:
    """Enforce SV++ copy, brand, and third-party tool naming policy on active docs."""
    errors: list[str] = []
    for md in files:
        rel_md = md.relative_to(ROOT)
        for lineno, line in strip_fenced_blocks(md.read_text(encoding="utf-8")):
            prose = _INLINE_CODE_RE.sub("", line)
            for label, pattern in _POLICY_PATTERNS:
                m = pattern.search(prose)
                if m:
                    errors.append(f"{rel_md}:{lineno}: policy violation ({label}): '{m.group(0)}'")
    return errors


def run_step(
    label: str,
    cmd: list[str],
    *,
    cwd: Path = ROOT,
    timeout: int = 180,
) -> list[str]:
    """Run an external verification command and return a list of errors on failure."""
    try:
        proc = subprocess.run(
            cmd,
            cwd=str(cwd),
            capture_output=True,
            text=True,
            timeout=timeout,
            check=False,
        )
    except FileNotFoundError:
        return [f"{label}: executable not found: {cmd[0]}"]
    except subprocess.TimeoutExpired:
        return [f"{label}: timed out after {timeout}s"]

    if proc.returncode != 0:
        detail = (proc.stderr.strip() or proc.stdout.strip() or f"exit {proc.returncode}")[-1200:]
        return [f"{label} failed (rc={proc.returncode}):\n{detail}"]
    return []


def check_doxygen() -> list[str]:
    """Run public and internal Doxygen builds and clean ``out/docs/doxygen/`` afterward."""
    out_dir = ROOT / "out" / "docs" / "doxygen"
    errors: list[str] = []
    try:
        (out_dir / "public").mkdir(parents=True, exist_ok=True)
        (out_dir / "internals").mkdir(parents=True, exist_ok=True)
        errors.extend(run_step("Doxygen public", ["doxygen", "docs/api/Doxyfile"]))
        errors.extend(run_step("Doxygen internals", ["doxygen", "docs/api/Doxyfile.internals"]))
    finally:
        shutil.rmtree(out_dir, ignore_errors=True)
    return errors


def check_zensical_build(strict: bool) -> list[str]:
    """Stage active ``docs/`` (excluding ``docs/archive/``) in a temp dir and build Zensical."""
    zensical_bin = shutil.which("zensical")
    if not zensical_bin:
        return ["Zensical build: 'zensical' executable not found on PATH"]

    with tempfile.TemporaryDirectory(prefix="svpp_zensical_") as tmp:
        stage = Path(tmp)
        shutil.copy2(ROOT / "zensical.toml", stage / "zensical.toml")
        shutil.copytree(
            DOCS_DIR,
            stage / "docs",
            ignore=shutil.ignore_patterns("archive"),
        )
        cmd = [zensical_bin, "build", "--clean"]
        if strict:
            cmd.append("--strict")
        return run_step("Zensical portal build", cmd, cwd=stage, timeout=180)


def _report(name: str, errs: list[str]) -> bool:
    """Print step status and return True when ``errs`` is empty."""
    if errs:
        print(f"[FAIL] {name}")
        for err in errs:
            print(f"  - {err}", file=sys.stderr)
        return False
    print(f"[PASS] {name}")
    return True


def main() -> int:
    """CLI entry point for the unified SV++ documentation verification gate."""
    ap = argparse.ArgumentParser(description="Verify SV++ docs, policy, scripts, and portal build")
    ap.add_argument(
        "--strict",
        action="store_true",
        help="Enable strict mode (passes --strict to zensical build and fails on any error)",
    )
    ap.add_argument(
        "--bin",
        type=Path,
        default=None,
        help="Optional svpp binary path to run gen_api_docs.py --check",
    )
    ap.add_argument(
        "--skip-doxygen",
        action="store_true",
        help="Skip Doxygen public & internals builds",
    )
    ap.add_argument(
        "--skip-ts",
        action="store_true",
        help="Skip workbench TypeScript typecheck (tsc --noEmit)",
    )
    args = ap.parse_args()

    active_docs = iter_active_docs()
    all_ok = True

    # 1. Relative links
    all_ok &= _report(
        f"1. Relative markdown links ({len(active_docs)} active files)",
        check_relative_links(active_docs),
    )

    # 2. Zensical nav completeness
    all_ok &= _report("2. zensical.toml nav completeness", check_zensical_nav())

    # 3. Copy & naming policy
    all_ok &= _report("3. Documentation copy & naming policy", check_policy(active_docs))

    # 4. Optional generated API docs freshness
    if args.bin is not None:
        all_ok &= _report(
            "4. Generated API docs freshness (gen_api_docs.py --check)",
            run_step(
                "gen_api_docs --check",
                [
                    sys.executable,
                    str(ROOT / "scripts/gen_api_docs.py"),
                    "--bin",
                    str(args.bin),
                    "--check",
                ],
            ),
        )
    else:
        print("[SKIP] 4. Generated API docs freshness (pass --bin <svpp> to enable)")

    # 5. Optional Doxygen public + internals
    if args.skip_doxygen:
        print("[SKIP] 5. Doxygen public & internals builds (--skip-doxygen)")
    else:
        all_ok &= _report("5. Doxygen public & internals builds", check_doxygen())

    # 6. Ruff Python script gate
    all_ok &= _report(
        "6. Ruff lint (D,E,F) on scripts/",
        run_step("ruff", ["ruff", "check", "--select", "D,E,F", "scripts/"]),
    )

    # 7. Workbench TS typecheck
    if args.skip_ts:
        print("[SKIP] 7. Workbench TypeScript typecheck (--skip-ts)")
    else:
        all_ok &= _report(
            "7. Workbench TypeScript typecheck (tsc --noEmit)",
            run_step(
                "tsc --noEmit",
                [
                    "npx",
                    "--prefix",
                    "apps/svpp-studio",
                    "tsc",
                    "-p",
                    "apps/svpp-studio/tsconfig.json",
                    "--noEmit",
                ],
            ),
        )

    # 8. Zensical build in isolated temp dir
    all_ok &= _report(
        f"8. Zensical portal build ({'strict' if args.strict else 'standard'})",
        check_zensical_build(strict=args.strict),
    )

    if not all_ok:
        print("\nDocs Verification Gate: FAILED", file=sys.stderr)
        return 1

    print("\nDocs Verification Gate: ALL CHECKS PASSED")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
