"""Regression checks for diagnostics in the IEEE conformance report."""

import hashlib
import subprocess
import tempfile
import unittest
from pathlib import Path
from unittest import mock

if __package__:
    from . import ieee_conformance as harness, ieee_review as review
    from .ieee_conformance import first_diag_line
else:
    import ieee_conformance as harness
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
                ("simulation preprocessing", ["--max-time", "500"]),
            ]:
                spec = self.make_spec(Path(tmp) / "x.sv", kind)
                with mock.patch.object(harness.subprocess, "run") as run:
                    run.return_value = subprocess.CompletedProcess([], 0, "", "")
                    harness.run_one_test(spec, Path("/test/sv++"), 1, 500)
                    actual = run.call_args.args[0]
                    self.assertEqual(actual[1:actual.index("-I")], command)

    def test_failed_log_is_not_a_rejection(self):
        with tempfile.TemporaryDirectory() as tmp:
            spec = self.make_spec(Path(tmp) / "x.sv")
            spec.should_fail = True
            for rc, status in [(0, "FAIL"), (1, "PASS"), (2, "PASS"), (3, "FAIL"),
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
                    review.prepare([spec], root, Path("unused"), 1)
                spec.should_fail = False
                review.prepare([spec], root, Path("unused"), 1)
                self.assertEqual(source.read_text(), original)
                self.assertEqual(spec.files[0].read_text(), original.replace("int n", "static int n"))
                source.write_text(original + "// changed\n")
                with self.assertRaises(ValueError):
                    review.prepare([spec], root, Path("unused"), 1)

    def test_bad_or_duplicate_correction_anchors_are_rejected(self):
        for lines in ([], [1, 1], [2], [-1]):
            with self.assertRaises(ValueError):
                review.amend("int n = 0;", "explicit_static", lines)
        with self.assertRaises(ValueError):
            review.amend("->e; ->e;", "arm_waiter", [])
        with self.assertRaises(ValueError):
            review.amend("module top; endmodule", "unknown", [])


if __name__ == "__main__":
    unittest.main()
