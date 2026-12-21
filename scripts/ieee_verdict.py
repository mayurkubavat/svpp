"""Typed CLI evidence checks shared by the IEEE corpus and expression gates."""

from __future__ import annotations

import json
import re
from pathlib import Path


def _unique_fields(pairs):
    fields = dict(pairs)
    if len(fields) != len(pairs):
        raise ValueError("duplicate key in CLI evidence")
    return fields


def read_payload(text: str) -> dict:
    """Never reinterpret malformed JSON as a successful console transcript."""
    try:
        result = json.loads(text, object_pairs_hook=_unique_fields)
    except ValueError:
        return {}
    return result if isinstance(result, dict) else {}


def run_error(data: dict, backend: str | None = None) -> str:
    """Return a reason if a positive simulation failed to complete cleanly."""
    if data.get("schema") != "svpp.run/1" or data.get("status") != "ok":
        return "missing or invalid svpp.run/1 evidence"
    if backend and data.get("backend") != backend:
        return f"wrong execution backend (expected {backend})"
    # A design with no explicit $finish can complete by exhausting the event queue.
    reason = data.get("stop_reason")
    if (data.get("verdict") != "pass" or reason not in ("finished", "event_exhausted")
            or data.get("finished") is not (reason == "finished")
            or data.get("hit_time_limit") is not False or data.get("interrupted") is not False):
        return f"unverified simulation verdict={data.get('verdict')} stop={reason}"
    for key in ("assertions_failed", "error_count", "fatal_count", "assertions_passed"):
        count = data.get(key)
        if type(count) is not int or count < 0 or (key != "assertions_passed" and count):
            return f"invalid or failing {key}={count}"
    if data.get("uvm_report_errors") is not False or data.get("first_assertion_failure"):
        return "contradictory assertion or UVM report evidence"
    if not isinstance(data.get("stdout"), str):
        return "missing simulation transcript"
    return ""


def compiler_errors(data: dict) -> list[dict] | None:
    """Verify both the bag and its counts, including the zero-error case."""
    entries = data.get("diagnostics")
    if (data.get("schema") != "svpp.diagnostics/1" or not isinstance(entries, list)
            or type(data.get("error_count")) is not int or data.get("truncated") is not False
            or any(not isinstance(d, dict) or d.get("severity") not in
                   ("error", "warning", "note", "remark") for d in entries)):
        return None
    errors = [d for d in entries if d["severity"] == "error"]
    if len(errors) != data["error_count"] or any(
        not isinstance(d.get("message"), str) or not d["message"].strip()
        or not isinstance(d.get("code"), str) or not re.fullmatch(r"E\d{4}", d["code"])
        for d in errors
    ):
        return None
    return errors


# Each reviewed negative binds a source identity to the first relevant diagnostic.
# Keep these independent of output from the binary under test. Unknown negatives
# require an explicit :expected_diagnostic: so a coincidental error cannot pass.
REJECTIONS = {
    "chapter-5/5.10-structure-arrays-illegal.sv": ("E3099", "assignment pattern"),
    "chapter-5/5.6--wrong-identifiers.sv": ("E2003", "expected identifier"),
    "chapter-5/5.7.1--integers-signed-illegal.sv": ("E1002", "digits after base"),
    "chapter-5/5.7.1--integers-unsized-illegal.sv": ("E2002", "got 'af'"),
    "chapter-5/5.7.2-real-constants-illegal.sv": ("E2002", "expected expression, got '.'"),
    "chapter-6/6.12--real_bit_select.sv": ("E3099", "packed select on a real"),
    "chapter-6/6.12--real_bit_select_idx.sv": ("E3099", "real index"),
    "chapter-6/6.12--real_edge.sv": ("E3099", "edge event control on a real"),
    "chapter-6/6.19--enum_value_inv.sv": ("E3099", "enum member"),
    "chapter-6/6.19--enum_xx_inv.sv": ("E3099", "two-state enum"),
    "chapter-6/6.19--enum_xx_inv_order.sv": ("E3099", "explicit value"),
    "chapter-6/6.19.3--enum_type_checking_inv.sv": ("E3099", "assignment to an enum"),
    "chapter-6/6.19.4--enum_numerical_expr_no_cast.sv": ("E3099", "assignment to an enum"),
    "chapter-6/6.20.5--specparam_inv.sv": ("E3099", "constant identifier 'delay'"),
    "chapter-6/6.5--variable_mixed_assignments.sv": ("E3099", "mix continuous and procedural"),
    "chapter-6/6.5--variable_multiple_assignments.sv": ("E3099", "multiple continuous assignments"),
    "chapter-6/6.5--variable_redeclare.sv": ("E3099", "redeclaration"),
    "chapter-6/6.9.2--vector_vectored_inv.sv": ("E3099", "vectored"),
    "chapter-7/arrays/packed/variable-slice-zero.sv": (
        "E3099",
        "part-select width must be positive",
    ),
    "chapter-7/structures/packed/default-value.sv": ("E2001", "default member initializer"),
    "chapter-8/8.21--abstract_class_inst.sv": ("E3099", "cannot instantiate abstract class"),
    "chapter-8/8.25.1--parametrized_class_invalid_scope_resolution.sv": (
        "E3099",
        "specialization",
    ),
    "chapter-8/8.26.3--type_access_implements_invalid.sv": ("E3019", "not inherited"),
    "chapter-8/8.26.4--illegal_forward_def_implements.sv": (
        "E3019",
        "declared before use as a base",
    ),
    "chapter-8/8.26.4--illegal_implements_parameter.sv": (
        "E3019",
        "cannot serve as an interface class base",
    ),
    "chapter-8/8.26.5--invalid_interface_instantiation.sv": (
        "E3099",
        "cannot instantiate abstract class",
    ),
    "chapter-8/8.26.6.1--name_conflict_unresolved.sv": ("E3019", "conflicting interface class"),
    "chapter-8/8.26.6.2--parameter_type_conflict_unresolved.sv": (
        "E3019",
        "declaration 'T' conflicts",
    ),
    "chapter-8/8.26.6.3--diamond_relationship_parametrized.sv": (
        "E3019", "conflicting interface class prototypes for 'fn' in 'ic3'"),
    "chapter-9/9.3.3--fork_return.sv": ("E3099", "return from a fork"),
    "chapter-10/10.3--proc-assignment--bad.sv": ("E3099", "procedural assignment to net"),
    "chapter-11/11.3.6--assign_in_expr_inv.sv": ("E2002", "got '='"),
    "chapter-11/11.4.14.3--unpack_stream_inv.sv": ("E3099", "stream size mismatch"),
    "chapter-11/11.9--tagged_union_member_access_inv.sv": ("E5001", "inactive tagged union member"),
    "chapter-13/13.4.1--function-void-return.sv": ("E3099", "void function cannot return a value"),
    "chapter-13/13.4.4--fork-invalid.sv": ("E3099", "function may only spawn fork...join_none"),
    "chapter-14/14.3--clocking-block-signals-error.sv": ("E3099", "procedural assignment to net"),
    "chapter-18/18.17.2--if-else-production-statements_0_fail.sv": (
        "E3005",
        "unknown identifier 'switch'",
    ),
    "chapter-18/18.17.2--if-else-production-statements_2_fail.sv": (
        "E3005",
        "unknown identifier 'switch'",
    ),
    "chapter-18/18.17.3--case-production-statements_0_fail.sv": (
        "E3005",
        "unknown identifier 'switch'",
    ),
    "chapter-18/18.17.6--aborting-productions-break-and-return_2_fail.sv": (
        "E2001", "unknown randsequence production 'secondi'"),
    "chapter-18/18.5.1--explicit-external-constraint_1.sv": ("E3099", "extern constraint"),
    "chapter-18/18.5.10--variable-ordering_1.sv": ("E3099", "solve"),
    "chapter-18/18.5.14--soft-constraints_2.sv": ("E3099", "soft constraint"),
    "chapter-18/18.5.2--pure-constraint_2.sv": ("E3099", "pure constraint"),
    "chapter-18/18.5.4--distribution_2.sv": ("E3099", "distribution"),
    "chapter-22/22.11--pragma-invalid.sv": ("E1506", "pragma_name"),
    **{f"chapter-22/22.12--line-illegal-{n}.sv": ("E1506", "invalid `line") for n in range(1, 6)},
    "chapter-22/22.3--resetall_illegal.sv": ("E1506", "resetall"),
    **{f"chapter-22/22.5.1--define-expansion_{n}.sv": ("E1505", "arguments, got")
       for n in (6, 7, 8, 12)},
    "chapter-22/22.5.1--define-expansion_18.sv": (
        "E1505",
        "expected '(' after function-like macro",
    ),
    "chapter-22/22.5.1--define-expansion_21.sv": ("E1001", "unterminated string literal"),
    "chapter-22/22.5.1--define-expansion_23.sv": ("E1506", "cannot redefine compiler directive"),
    "chapter-22/22.7--timescale-basic-3.sv": ("E1508", "timescale magnitude"),
    "chapter-22/22.7--timescale-basic-4.sv": ("E1508", "precision must not be coarser"),
    **{f"chapter-22/22.9--unconnected_drive-invalid-{n}.sv": ("E1506", "unconnected_drive")
       for n in range(1, 4)},
}

# These negative assertions must first fail on the designated edge, at their
# assertion directive. The 50-unit half-period clocks start low in each case.
ASSERTION_NEGATIVES = {
    "chapter-16/16.10--property-local-var-fail.sv": (69, 450),
    "chapter-16/16.10--sequence-local-var-fail.sv": (69, 450),
    "chapter-16/16.15--property-disable-iff-fail.sv": (55, 50),
}

# Both tasks are invoked four times. The static one has two mutually exclusive
# displays. Bind reviewed dynamic counts to source bytes, independent of logs.
MARKER_COUNTS = {
    "46b342ec5015e579cd72989c1be3d2f57485547e252600d754839574281515d7": 4,
    "d6701f84153a63bdc95a3392c892d1d75838a54b320a3464bc27c50554a00a6a": 4,
}


def rejection_error(spec, rc: int, data: dict) -> str:
    """Require the intended phase. A failed transcript or a wrong-stage error is insufficient."""
    expected_code, expected_text = REJECTIONS.get(spec.rel_path, ("", ""))
    assertion_case = spec.rel_path in ASSERTION_NEGATIVES
    phase = "runtime" if assertion_case or expected_code == "E5001" else spec.rejection_phase
    if rc == 0:
        return f"false accept on should_fail test ({spec.should_fail_because or 'should_fail=1'})"
    if phase not in ("compile", "runtime") or rc != (2 if phase == "runtime" else 1):
        return f"expected a {phase} rejection, got rc={rc}"
    builtin = re.search(
        r"\b(rand_mode|constraint_mode|randomize)\(\) method is built-in",
        spec.should_fail_because,
    )
    if not (expected_code or assertion_case or builtin or spec.expected_diagnostic):
        return "unreviewed negative requires :expected_diagnostic:"
    if phase == "runtime":
        if (
            spec.mode != "simulation"
            or data.get("hit_time_limit")
            or data.get("interrupted")
            or data.get("verdict") == "incomplete"
        ):
            return "runtime rejection requires an executing simulation"
        if data.get("schema") == "svpp.run/1":
            first = data.get("first_assertion_failure")
            if (
                data.get("verdict") != "fail"
                or data.get("stop_reason") not in ("finished", "event_exhausted")
                or data.get("hit_time_limit") is not False
                or data.get("interrupted") is not False
                or type(data.get("assertions_failed")) is not int
                or data["assertions_failed"] <= 0
                or not isinstance(first, dict)
                or not isinstance(first.get("message"), str)
                or not first["message"]
                or Path(str(first.get("file", ""))).name != spec.abs_path.name
                or (
                    assertion_case
                    and (first.get("line"), first.get("time"))
                    != ASSERTION_NEGATIVES[spec.rel_path]
                )
                or (
                    spec.expected_diagnostic
                    and spec.expected_diagnostic not in first["message"]
                )
                or expected_code == "E5001"
            ):
                return "missing expected runtime assertion failure at the target source"
            return ""
        if assertion_case:
            return "expected a named assertion failure, not a runtime error"
    errors = compiler_errors(data)
    if not errors:
        return f"missing structured {phase} diagnostic"
    error = errors[0]
    code, message = error["code"], error["message"]
    if phase == "runtime" and code != "E5001":
        return f"wrong runtime diagnostic {code}"
    if phase == "compile" and (code == "E2004" or code.startswith(("E4", "E5", "E9"))):
        return f"non-compiler diagnostic {code}"
    loc = error.get("location", {})
    if (not isinstance(loc, dict) or not isinstance(loc.get("file"), str)
            or any(type(loc.get(k)) is not int or loc[k] <= 0 for k in ("line", "column"))):
        return "missing or malformed diagnostic location"
    # Runtime tagged-union diagnostics provide a line but omit the file.
    if not loc["file"] and not (expected_code == "E5001" and loc["line"] == 31):
        return "diagnostic lacks its source"
    if expected_code and (code != expected_code or expected_text not in message):
        return f"expected {expected_code} containing {expected_text!r}, got {code}"
    if builtin and (
        code != "E3099"
        or builtin[1] not in message
        or not re.search(r"overrid", message, re.I)
    ):
        return f"wrong rejection for built-in method {builtin[1]}"
    if spec.expected_diagnostic and spec.expected_diagnostic not in (code, error.get("slug")):
        return f"expected diagnostic {spec.expected_diagnostic}, got {code}"
    if loc["file"] and Path(loc["file"]).name != spec.abs_path.name:
        return "first error belongs to a different source"
    return ""
