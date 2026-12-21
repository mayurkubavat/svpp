"""Apply audited fixture edits to isolated copies. The default suite never calls this module."""

from __future__ import annotations

import hashlib
import json
from pathlib import Path
from typing import TYPE_CHECKING

if TYPE_CHECKING:
    from ieee_conformance import TestSpec


def replace_once(text: str, old: str, new: str) -> str:
    """Replace a unique substring ``old`` with ``new`` or raise ``ValueError``."""
    if text.count(old) != 1:
        raise ValueError(f"expected one fixture anchor for {old!r}")
    return text.replace(old, new, 1)


# Each pair removes a masking issue while keeping the tested construct illegal.
NEGATIVE_REPAIRS = {
    "vectored_net": ("logic vectored [15:0] a = 0;", "wire vectored [15:0] a;"),
    "stream_lifetime": ("int d = {<<", "automatic int d = {<<"),
    "named_production": ("zero2 :", "zero :"),
}


def amend(text: str, action: str, lines: list[int]) -> str:
    """Preserve assertion values, operands and design logic."""
    if action in NEGATIVE_REPAIRS:
        return replace_once(text, *NEGATIVE_REPAIRS[action])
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


def prepare(specs: list[TestSpec], directory: Path) -> dict:
    """Reject stale inputs and never convert a negative test to a positive one."""
    manifest_path = Path(__file__).with_name("ieee_fixtures.json")
    manifest = json.loads(manifest_path.read_text(encoding="utf-8"))
    applied = {}
    for index, spec in enumerate(specs):
        entry = manifest.get(spec.rel_path)
        if entry is None:
            continue
        source = spec.abs_path.read_bytes()
        digest = hashlib.sha256(source).hexdigest()
        # sv-tests f0c58e9 includes fixes for three old cases. Run these exact
        # sources unchanged and exclude them from the correction count.
        if not spec.should_fail and digest == entry.get("upstream_fixed_sha256"):
            continue
        if spec.should_fail != (entry["action"] in NEGATIVE_REPAIRS) or digest != entry["sha256"]:
            raise ValueError(f"fixture changed, review required for {spec.rel_path}")
        work = directory / str(index)
        work.mkdir()
        action = entry["action"]
        if action == "seed_coverage":
            # Run setup inside this test's timeout and result handling. A missing
            # adapter must fail this one test without masking unrelated results.
            if spec.mode != "simulation":
                raise ValueError(f"coverage input requires a simulation for {spec.rel_path}")
            spec.seed_coverage = True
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

