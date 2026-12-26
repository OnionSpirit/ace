"""Synthetic validation tests; never execute benchmark binaries."""
import copy
import unittest
from unittest import mock
from pathlib import Path
import tempfile
import json
import contextlib
import io
import compare


def document(batch=8, unit="ns", name="bm_pair_x", repetitions=2):
    return {"benchmarks": [{"name": name, "run_type": "iteration", "batch": batch,
                            "time_unit": unit, "real_time": 80 + i * 16,
                            "repetition_index": i, "repetitions": repetitions}
                           for i in range(repetitions)]}


class ComparisonTests(unittest.TestCase):
    def test_normalization_and_aggregate_exclusion(self):
        data = document(unit="us")
        data["benchmarks"].append({"name": "aggregate", "run_type": "aggregate"})
        parsed = compare.observations(data, 2)
        self.assertEqual(parsed["bm_pair_x"]["samples"], [80000, 96000])
        runs = {label: [parsed, parsed] for label in ("ACE", "Asio")}
        text = compare.report(compare.combine(runs, 2, 1))
        self.assertIn("11000.000 [10000.000..12000.000]", text)
        self.assertIn("| 1.000 |", text)
        # Concurrent waits overlap. Only the complete batch represents elapsed time.
        timer = compare.observations(document(name="bm_pair_timer/real_time"), 2)
        runs = {label: [timer, timer] for label in ("ACE", "Asio")}
        self.assertIn("| — | — | 1.000 |", compare.report(compare.combine(runs, 2, 1)))

    def test_missing_empty_duplicate_and_error_observations(self):
        variants = [ {"benchmarks": []}, document(), document(), document(), document() ]
        variants[1]["benchmarks"].pop()
        variants[2]["benchmarks"][1]["repetition_index"] = 0
        variants[3]["benchmarks"][0]["error_occurred"] = True
        variants[4]["benchmarks"][0]["skipped"] = True
        for value in variants:
            with self.subTest(value=value), self.assertRaises(ValueError):
                compare.observations(value, 2)

    def test_invalid_batch_units_time_and_repetitions(self):
        for key, value in (("batch", 0), ("batch", 1.5), ("batch", True),
                           ("time_unit", "ticks"), ("real_time", float("nan")),
                           ("real_time", 0), ("repetitions", 3)):
            data = document()
            data["benchmarks"][0][key] = value
            with self.subTest(key=key, value=value), self.assertRaises(ValueError):
                compare.observations(data, 2)

    def test_pair_mismatch_and_process_count(self):
        original = compare.observations(document(), 2)
        for other in (document(batch=16), document(unit="us"), document(name="other")):
            parsed = compare.observations(other, 2)
            with self.assertRaises(ValueError):
                compare.combine({"ACE": [original, original], "Asio": [parsed, parsed]}, 2, 1)
        with self.assertRaises(ValueError):
            compare.combine({"ACE": [original], "Asio": [original]}, 2, 1)
        with self.assertRaises(ValueError):
            compare.report({})

    def test_nonzero_process_exit_preserves_failure_artifacts(self):
        with tempfile.TemporaryDirectory() as temporary:
            info = {"path": "/synthetic/benchmark", "sha256": "synthetic", "size": 1}
            with mock.patch.object(compare, "binary_info", return_value=info), \
                    mock.patch.object(compare.platform, "platform", return_value="synthetic"), \
                    mock.patch.object(compare.subprocess, "run", return_value=mock.Mock(returncode=7)) as run, \
                    contextlib.redirect_stderr(io.StringIO()):
                self.assertEqual(compare.main(["--out", temporary]), 1)
            self.assertEqual(run.call_count, 1)
            directories = list(Path(temporary).iterdir())
            self.assertEqual(len(directories), 1)
            manifest = json.loads((directories[0] / "manifest.json").read_text())
            self.assertEqual(manifest["status"], "failed")
            self.assertEqual(manifest["runs"][0]["returncode"], 7)
            self.assertIn("Comparison failed", (directories[0] / "report.md").read_text())

    def test_unequal_sample_counts(self):
        parsed = compare.observations(document(), 2)
        broken = copy.deepcopy(parsed)
        broken["bm_pair_x"]["samples"].pop()
        with self.assertRaises(ValueError):
            compare.combine({"ACE": [parsed, parsed], "Asio": [broken, parsed]}, 2, 1)


if __name__ == "__main__":
    unittest.main()
