"""Apply audited fixture edits to isolated copies. The default suite never calls this module."""

from __future__ import annotations

import hashlib
import json
import subprocess
from pathlib import Path
from typing import TYPE_CHECKING

if TYPE_CHECKING:
    from ieee_conformance import TestSpec


def replace_once(text: str, old: str, new: str) -> str:
    if text.count(old) != 1:
        raise ValueError(f"expected one fixture anchor for {old!r}")
    return text.replace(old, new, 1)


def amend(text: str, action: str, lines: list[int]) -> str:
    """Preserve assertion values, operands and design logic."""
    if action == "explicit_static":
        parts = text.splitlines(keepends=True)
        if not lines or len(set(lines)) != len(lines):
            raise ValueError("expected unique declaration lines")
        for line in lines:
            if not 1 <= line <= len(parts):
                raise ValueError(f"invalid declaration line {line}")
            before = parts[line - 1]
            body = before.lstrip()
            if "=" not in body or body.startswith(("automatic ", "static ")):
                raise ValueError(f"unexpected declaration at line {line}")
            parts[line - 1] = before[:len(before) - len(body)] + "static " + body
        return "".join(parts)
    if action == "quote_pattern":
        # %p starts with an apostrophe. Quote both string operands with double quotes.
        return replace_once(text, "('%p' == ''{valid:10}')", r"""(\"%p\" == \"'{valid:10}\")""")
    if action == "arm_waiter":
        return replace_once(text, "->e;", "#0 ->e;")
    if action == "sample_after_nba":
        return replace_once(text, "assert final (", "#1 assert final (")
    if action == "readable_file":
        return replace_once(text, '$fopen("tmp.txt", "w")', '$fopen("tmp.txt", "r+")')
    raise ValueError(f"unknown fixture action {action!r}")


def prepare(specs: list[TestSpec], directory: Path, binary: Path, timeout: float) -> dict:
    """Reject stale inputs and never convert a negative test to a positive one."""
    manifest = json.loads(Path(__file__).with_name("ieee_fixtures.json").read_text(encoding="utf-8"))
    applied = {}
    for index, spec in enumerate(specs):
        entry = manifest.get(spec.rel_path)
        if entry is None:
            continue
        source = spec.abs_path.read_bytes()
        if spec.should_fail or hashlib.sha256(source).hexdigest() != entry["sha256"]:
            raise ValueError(f"fixture changed, review required for {spec.rel_path}")
        work = directory / str(index)
        work.mkdir()
        action = entry["action"]
        if action == "seed_coverage":
            # The fixture loads a cumulative database. Create a real one with the binary under test.
            seed = work / "seed.sv"
            seed.write_text("module seed; initial $finish; endmodule\n", encoding="utf-8")
            db = work / "coverage.db"
            subprocess.run(
                [binary, "--cov-out", db, seed], cwd=work, capture_output=True,
                timeout=timeout, check=True,
            )
            if db.stat().st_size == 0:
                raise ValueError("empty seed coverage database")
            spec.sim_input = db
        else:
            target = work / spec.abs_path.name
            revised = amend(source.decode("utf-8"), action, entry.get("lines", []))
            target.write_text(revised, encoding="utf-8")
            if spec.files.count(spec.abs_path) != 1:
                raise ValueError(f"unexpected source list for {spec.rel_path}")
            spec.files[spec.files.index(spec.abs_path)] = target
            if action == "readable_file":
                spec.sim_input = work / "tmp.txt"
                spec.sim_input.touch()
        applied[spec.rel_path] = entry
    return applied

