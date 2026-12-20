"""Regression checks for diagnostics in the IEEE conformance report."""

import contextlib
import hashlib
import io
import json
import subprocess
import tempfile
import unittest
from pathlib import Path
from unittest import mock

if __package__:
    from . import ieee_conformance as harness, ieee_expr_oracle as oracle, ieee_review as review
    from .ieee_conformance import first_diag_line
else:
    import ieee_conformance as harness
    import ieee_expr_oracle as oracle
    import ieee_review as review
    from ieee_conformance import first_diag_line


class FirstDiagnosticTest(unittest.TestCase):
    failure = "sv++: fail: assertion failed at t=0 (counter.sv:61)"

    def test_cli_assertion_survives_uvm_summary(self):
        stdout = "UVM_ERROR :    0\nUVM_FATAL :    0\n"
        self.assertEqual(first_diag_line(stdout, "running\n" + self.failure), self.failure)

    def test_zero_counts_do_not_mask_an_error_in_the_same_stream(self):
        error = "UVM_ERROR @ 12: scoreboard mismatch"
        self.assertEqual(first_diag_line("UVM_FATAL: 0\n" + error, ""), error)

    def test_zero_counts_alone_are_not_diagnostics(self):
        self.assertEqual(first_diag_line("UVM_ERROR : 0\nUVM_FATAL : 0", ""), "")

    def test_first_actionable_error_wins(self):
        error = "test.sv:5: error: unknown variable"
        self.assertEqual(first_diag_line("", error + "\n" + self.failure), error)

    def test_nonzero_count_is_preserved(self):
        self.assertEqual(first_diag_line("running\nUVM_ERROR : 1", ""), "UVM_ERROR : 1")

    def test_fallback_still_prefers_stderr_and_limits_length(self):
        self.assertEqual(first_diag_line("user output", "\n" + "x" * 300), "x" * 220)


class ModeAndVerdictTest(unittest.TestCase):
    def make_spec(self, source, kind="simulation"):
        source.write_text(f"/*\n:type: {kind}\n*/\nmodule top; endmodule\n")
        return harness.parse_test_file(source, "chapter-22", source.parent, None)

    def test_preprocessing_only_is_a_distinct_phase(self):
        with tempfile.TemporaryDirectory() as tmp:
            for kind, command in [
                ("preprocessing", ["check", "--preprocess-only"]),
                ("preprocessing parsing", ["check"]),
                ("simulation preprocessing", ["--max-time", "500", "--strict-time-limit", "--json"]),
            ]:
                spec = self.make_spec(Path(tmp) / "x.sv", kind)
                with mock.patch.object(harness.subprocess, "run") as run:
                    run.return_value = subprocess.CompletedProcess([], 0, "", "")
                    harness.run_one_test(spec, Path("/test/sv++"), 1, 500)
                    actual = run.call_args.args[0]
                    self.assertEqual(actual[1:actual.index("-I")], command + ["--diag-format=json"])

    def test_failed_log_is_not_a_rejection(self):
        with tempfile.TemporaryDirectory() as tmp:
            spec = self.make_spec(Path(tmp) / "x.sv")
            spec.should_fail = True
            for rc, status in [(0, "FAIL"), (1, "FAIL"), (2, "FAIL"), (3, "FAIL"),
                               (4, "FAIL"), (5, "FAIL"), (-11, "CRASH")]:
                with mock.patch.object(harness.subprocess, "run") as run:
                    run.return_value = subprocess.CompletedProcess([], rc, ":assert: (0 == 1)", "")
                    result = harness.run_one_test(spec, Path("/test/sv++"), 1, 500)
                    self.assertEqual(result.status, status, rc)

    def test_fixture_changes_require_an_exact_match_and_keep_the_original(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            source = root / "x.sv"
            spec = self.make_spec(source)
            original = "module top; initial begin\n  int n = 4;\nend endmodule\n"
            source.write_text(original)
            entry = {"action": "explicit_static", "lines": [2],
                     "sha256": hashlib.sha256(source.read_bytes()).hexdigest()}
            with mock.patch.object(review.json, "loads", return_value={"x.sv": entry}):
                spec.should_fail = True
                with self.assertRaises(ValueError):
                    review.prepare([spec], root)
                spec.should_fail = False
                review.prepare([spec], root)
                self.assertEqual(source.read_text(), original)
                self.assertEqual(spec.files[0].read_text(), original.replace("int n", "static int n"))
                source.write_text(original + "// changed\n")
                with self.assertRaises(ValueError):
                    review.prepare([spec], root)

    def test_upstream_fixed_source_runs_unmodified_but_is_still_executed(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            source = root / "x.sv"
            spec = self.make_spec(source)
            entry = {"action": "arm_waiter", "sha256": "old",
                     "upstream_fixed_sha256": hashlib.sha256(source.read_bytes()).hexdigest()}
            with mock.patch.object(review.json, "loads", return_value={"x.sv": entry}):
                self.assertEqual(review.prepare([spec], root), {})
                self.assertEqual(spec.files, [source.resolve()])
                spec.should_fail = True
                with self.assertRaises(ValueError):
                    review.prepare([spec], root)

    def test_coverage_seed_fails_only_affected_case(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            spec = self.make_spec(root / "x.sv")
            other = self.make_spec(root / "y.sv")
            entry = {"action": "seed_coverage", "sha256": hashlib.sha256(spec.abs_path.read_bytes()).hexdigest()}
            with mock.patch.object(review.json, "loads", return_value={"x.sv": entry}):
                review.prepare([spec, other], root)
            good = subprocess.CompletedProcess([], 0, json.dumps(run_data()), "")
            for rc, status in [(4, "FAIL"), (-11, "CRASH"), (0, "FAIL")]:
                setup = subprocess.CompletedProcess([], rc, good.stdout, "disabled" if rc else "")
                with mock.patch.object(harness.subprocess, "run", side_effect=[setup, good]) as run:
                    result = harness.run_one_test(spec, Path("/svpp"), 1, 200)
                    self.assertEqual(result.status, status)
                    self.assertEqual(result.evidence["stage"], "seed_coverage")
                    self.assertEqual(harness.run_one_test(other, Path("/svpp"), 1, 200).status, "PASS")
                    self.assertEqual(run.call_count, 2)

    def test_coverage_setup_alone_never_passes_fixture(self):
        with tempfile.TemporaryDirectory() as tmp:
            spec = self.make_spec(Path(tmp) / "x.sv")
            spec.seed_coverage = True

            def simulate(cmd, **kwargs):
                if "--cov-out" in cmd:
                    Path(kwargs["cwd"], "coverage.db").write_bytes(b"data")
                    return subprocess.CompletedProcess([], 0, json.dumps(run_data()), "")
                return subprocess.CompletedProcess([], 4, "", "failed")

            with mock.patch.object(harness.subprocess, "run", side_effect=simulate) as run:
                self.assertEqual(harness.run_one_test(spec, Path("/svpp"), 1, 200).status, "FAIL")
                self.assertEqual(run.call_count, 2)

    def test_reviewed_negative_preserves_the_forbidden_construct(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            spec = self.make_spec(root / "x.sv")
            original = "module top; logic vectored [15:0] a = 0; assign a[1] = 1; endmodule"
            spec.abs_path.write_text(original)
            entry = {"action": "vectored_net", "sha256": hashlib.sha256(spec.abs_path.read_bytes()).hexdigest()}
            with mock.patch.object(review.json, "loads", return_value={"x.sv": entry}):
                with self.assertRaises(ValueError):
                    review.prepare([spec], root)
                spec.should_fail = True
                review.prepare([spec], root)
            self.assertTrue(spec.should_fail)
            self.assertIn("wire vectored [15:0] a; assign a[1]", spec.files[0].read_text())
            self.assertEqual(original, spec.abs_path.read_text())

    def test_bad_or_duplicate_correction_anchors_are_rejected(self):
        for lines in ([], [1, 1], [2], [-1]):
            with self.assertRaises(ValueError):
                review.amend("int n = 0;", "explicit_static", lines)
        with self.assertRaises(ValueError):
            review.amend("->e; ->e;", "arm_waiter", [])
        with self.assertRaises(ValueError):
            review.amend("module top; endmodule", "unknown", [])



def run_data(**updates):
    return dict({
        "schema": "svpp.run/1", "status": "ok", "verdict": "pass", "backend": "scalar",
        "stop_reason": "finished", "finished": True, "hit_time_limit": False, "interrupted": False,
        "assertions_passed": 0, "assertions_failed": 0, "error_count": 0, "fatal_count": 0,
        "uvm_report_errors": False, "stdout": ":assert: (42 == 42)\n"
    }, **updates)


def diagnostics(code="E3099", message="assignment to an enum"):
    return {"schema": "svpp.diagnostics/1", "truncated": False, "error_count": int(bool(code)),
            "diagnostics": [{"severity": "error", "code": code, "message": message,
                             "location": {"file": "x.sv", "line": 3, "column": 1}}] if code else []}


class EvidenceTest(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.root = Path(tmp.name)
        self.source = self.root / "x.sv"
        self.spec = self.parse('initial $display(":assert: (42 == 42)");')

    def parse(self, code, meta=""):
        self.source.write_text(f"/*\n:type: simulation\n{meta}\n*/\nmodule top; {code} endmodule\n")
        return harness.parse_test_file(self.source, "chapter-6", self.root, None)

    def check(self, data, rc=0):
        text = json.dumps(data) if not isinstance(data, str) else data
        proc = subprocess.CompletedProcess([], rc, text, "")
        with mock.patch.object(harness.subprocess, "run", return_value=proc):
            return harness.run_one_test(self.spec, Path("/test/sv++"), 1, 500)

    def test_only_complete_positive_runs_pass(self):
        for data in (run_data(), run_data(stop_reason="event_exhausted", finished=False)):
            self.assertEqual(self.check(data).status, "PASS")
        duplicate = '{"verdict": "fail", ' + json.dumps(run_data())[1:]
        for data in ("", "garbage", [], {}, duplicate, run_data(verdict="incomplete"),
                     run_data(hit_time_limit=True), run_data(interrupted=True), run_data(finished=False),
                     run_data(error_count=True), run_data(fatal_count=1), run_data(uvm_report_errors=True),
                     run_data(assertions_failed=1), run_data(stop_reason="max_time")):
            with self.subTest(data=data):
                self.assertEqual(self.check(data).status, "FAIL")

    def test_missing_repeated_empty_and_false_markers_fail(self):
        for out in ("", run_data()["stdout"] * 2, ":assert: ", ":assert: (0 == 1)"):
            self.assertEqual(self.check(run_data(stdout=out)).status, "FAIL", out)
        self.spec = self.parse('initial repeat (2) $display(":assert: 1");', ":assert_count: 2")
        self.assertEqual(self.check(run_data(stdout=":assert: 1\n:assert: 1\n")).status, "PASS")

        self.spec = self.parse('initial if (0) $display(":assert: 1");', ":assert_count: 0")
        self.assertEqual(self.check(run_data(stdout="")).status, "PASS")
        self.assertEqual(self.check(run_data()).status, "FAIL")

    def test_native_assertion_and_uvm_cannot_silently_disappear(self):
        self.spec = self.parse('initial assert (1);')
        self.assertEqual(self.check(run_data(stdout="")).status, "FAIL")
        self.assertEqual(self.check(run_data(stdout="", assertions_passed=1)).status, "PASS")
        self.spec = self.parse('initial run_test();', ':tags: uvm')
        self.assertEqual(self.check(run_data(stdout="")).status, "FAIL")
        self.assertEqual(self.check(run_data(stdout="UVM_ERROR : 0\nUVM_FATAL : 0\n")).status, "PASS")

    def test_compiler_check_requires_typed_success(self):
        self.spec.mode = "check"
        self.assertEqual(self.check(diagnostics("")).status, "PASS")
        for data in (diagnostics(), run_data(), dict(diagnostics(""), truncated=True), ""):
            self.assertEqual(self.check(data).status, "FAIL")

    def test_compiler_negative_requires_the_right_diagnostic_and_phase(self):
        self.spec.should_fail = True
        self.spec.rel_path = "chapter-6/6.19.3--enum_type_checking_inv.sv"
        self.assertEqual(self.check(diagnostics(), 1).status, "PASS")
        for rc, data in ((2, diagnostics()), (1, diagnostics("E1010")), (1, diagnostics("")),
                         (1, diagnostics(message="unrelated syntax error")),
                         (1, dict(diagnostics(), error_count=2))):
            self.assertEqual(self.check(data, rc).status, "FAIL")
        self.spec = self.parse("", ":should_fail_because: rand_mode() method is built-in")
        self.assertEqual(self.check(diagnostics(), 1).status, "FAIL")
        self.assertEqual(self.check(diagnostics(message="cannot override rand_mode"), 1).status, "PASS")

    def test_unreviewed_negative_requires_diagnostic_and_source(self):
        self.spec = self.parse("", ":should_fail: 1")
        self.assertEqual(self.check(diagnostics(), 1).status, "FAIL")
        self.spec.expected_diagnostic = "E3099"
        self.assertEqual(self.check(diagnostics(), 1).status, "PASS")
        for location in (None, {}, {"file": "other.sv", "line": 3, "column": 1},
                         {"file": "", "line": 3, "column": 1}, {"file": "x.sv", "line": False, "column": 1}):
            data = diagnostics()
            data["diagnostics"][0]["location"] = location
            self.assertEqual(self.check(data, 1).status, "FAIL")

    def test_masking_errors_and_unavailable_adapters_never_satisfy_negatives(self):
        self.spec.should_fail = True
        for name, code, message in (
            ("chapter-6/6.9.2--vector_vectored_inv.sv", "E2002", "syntax error near vectored"),
            ("chapter-11/11.4.14.3--unpack_stream_inv.sv", "E3099", "specify static or automatic lifetime"),
            ("chapter-18/18.17.3--case-production-statements_0_fail.sv", "E2001", "unknown production"),
            ("chapter-18/18.5.4--distribution_2.sv", "E2004", "distribution requires CRV support"),
            ("chapter-8/8.26.6.3--diamond_relationship_parametrized.sv", "E3019", "unrelated specialization"),
        ):
            self.spec.rel_path = name
            with self.subTest(name=name):
                self.assertEqual(self.check(diagnostics(code, message), 1).status, "FAIL")

    def test_runtime_assertion_requires_the_expected_edge_and_line(self):
        self.spec.should_fail = True
        self.spec.rel_path = "chapter-16/16.15--property-disable-iff-fail.sv"
        for line, time, status in ((55, 50, "PASS"), (54, 50, "FAIL"), (55, 150, "FAIL")):
            failure = dict(file="x.sv", message="assertion failed", line=line, time=time)
            data = run_data(verdict="fail", assertions_failed=1, first_assertion_failure=failure)
            self.assertEqual(self.check(data, 2).status, status)

    def test_svlang_sibling_cross_check_needs_both_compilers_and_correct_reason(self):
        reference = subprocess.CompletedProcess([], 0, "0 error(s), 0 warning(s)\n", "")
        candidate = subprocess.CompletedProcess([], 0, json.dumps(diagnostics("")), "")
        self.assertEqual(oracle.validate_compilers(candidate, reference, self.source, []), "")
        self.assertTrue(oracle.validate_compilers(candidate, reference, self.source, [(11, 16)]))
        reference.stdout = ""
        self.assertTrue(oracle.validate_compilers(candidate, reference, self.source, []))
        issue = diagnostics(message="'new' is only legal on the RHS")
        issue["diagnostics"][0]["location"] = dict(file=str(self.source), line=11, column=16)
        candidate = subprocess.CompletedProcess([], 1, json.dumps(issue), "")
        msg = f"{self.source}:11:16: error: 'new' is only legal on the RHS\n1 error(s), 0 warning(s)\n"
        reference = subprocess.CompletedProcess([], 1, msg, "")
        self.assertEqual(oracle.validate_compilers(candidate, reference, self.source, [(11, 16)]), "")
        reference.stdout = msg.replace(":16:", ":13:")
        self.assertTrue(oracle.validate_compilers(candidate, reference, self.source, [(11, 16)]))
        with mock.patch.object(oracle.subprocess, "run") as run:
            result = oracle.run_svlang_cross_check(Path("/svpp"), self.root, Path("/svlang"))
            self.assertFalse(result["ok"])
            self.assertEqual(result["checked"], 0)
            run.assert_not_called()

    def test_runtime_negative_does_not_accept_a_compile_error(self):
        self.spec = self.parse("", ":should_fail: 1\n:rejection_phase: runtime\n:expected_diagnostic: prop")
        self.assertEqual(self.check(diagnostics(), 1).status, "FAIL")
        failure = run_data(verdict="fail", assertions_failed=1,
                           first_assertion_failure={"file": "x.sv", "message": "prop failed"})
        self.assertEqual(self.check(failure, 2).status, "PASS")
        self.assertEqual(self.check(dict(failure, hit_time_limit=True), 2).status, "FAIL")
        failure["first_assertion_failure"]["file"] = "different.sv"
        self.assertEqual(self.check(failure, 2).status, "FAIL")

    def test_gate_exits_nonzero_for_failures_and_empty_selections(self):
        argv = ["ieee_conformance", "--svpp", __file__, "--in-repo-dir", str(self.root),
                "--sv-tests-dir", str(self.root / "missing"), "--chapter", "in-repo"]
        with contextlib.redirect_stdout(io.StringIO()), contextlib.redirect_stderr(io.StringIO()):
            with mock.patch("sys.argv", argv), mock.patch.object(harness.subprocess, "run") as run:
                run.return_value = subprocess.CompletedProcess([], 0, json.dumps(run_data(stdout="")), "")
                self.assertEqual(harness.main(), 1)
            with mock.patch("sys.argv", argv[:-2]):
                self.assertEqual(harness.main(), 2)
            with mock.patch("sys.argv", argv + ["--filter", "missing"]), self.assertRaises(SystemExit) as exc:
                harness.main()
            self.assertEqual(exc.exception.code, 2)

    def test_oracle_rejects_empty_or_untyped_evidence_and_wrong_backend(self):
        for data in (run_data(stdout=""), run_data(backend="parallel"), [], run_data(interrupted=True)):
            proc = subprocess.CompletedProcess([], 0, json.dumps(data), "")
            with mock.patch.object(oracle.subprocess, "run", return_value=proc):
                result = oracle.run_svpp(Path("sv++"), self.source, "scalar", None)
                self.assertTrue(result["evidence_error"])

    def test_oracle_note_does_not_mask_an_unrelated_failure(self):
        self.source.write_text("// oracle-note: insim (known mismatch on the first line)\n")
        argv = ["oracle", "--fixtures-dir", str(self.root), "--svpp", __file__, "--insim", __file__,
                "--no-iverilog", "--no-verilator", "--json"]
        result = io.StringIO()
        with mock.patch("sys.argv", argv), contextlib.redirect_stdout(result), \
                mock.patch.object(oracle, "run_svpp", return_value={"returncode": 0, "stdout": "ok"}), \
                mock.patch.object(oracle, "run_insim", return_value=("ok\nFAIL unrelated", None)):
            self.assertEqual(oracle.main(), 1)
        self.assertEqual(json.loads(result.getvalue())["cases"][0]["insim"], "MISMATCH")


if __name__ == "__main__":
    unittest.main()
