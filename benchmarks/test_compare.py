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


def timer_document(kind="batch", count=8192):
    data = document(batch=count, name=f"bm_pair_timer_{kind}/{count}/real_time")
    for i, row in enumerate(data["benchmarks"]):
        if kind == "churn":
            row.update(arm_ns=20 + i * 4, cancel_ns=10 + i * 2)
        else:
            row.update(mean_late_ns=10 + i * 2, max_late_ns=30 + i * 6)
    return data


class ComparisonTests(unittest.TestCase):
    def test_request_latency_and_throughput_have_different_units(self):
        data = document(batch=8, name="bm_pair_rpc/1/64/real_time")
        for i, row in enumerate(data["benchmarks"]):
            row.update(iterations=10, requests=80, p50_us=1 + i, p95_us=3, p99_us=4 + i)
        values = compare.observations(data, 2)
        merged = compare.combine({s: [values, values] for s in ("ACE", "Asio")}, 2, 1)
        report = compare.report(merged)
        self.assertIn("p99", report)
        self.assertIn("Operations/s", report)
        self.assertIn("4.500 [4.000..5.000]", report)
        # Median throughput is computed per repetition from wall time, not from latency.
        self.assertIn("91666666.667", report)
        self.assertIn("| — | — | 1.000 |", report)

    def test_application_latency_requires_complete_ordered_samples(self):
        for case in ("rpc", "rpc_file", "rpc_scatter", "pipeline", "fanout", "transaction", "deadline", "file_read"):
            data = document(batch=8, name=f"bm_pair_{case}/1/real_time")
            for row in data["benchmarks"]:
                row.update(iterations=10, requests=80, p50_us=1, p95_us=3, p99_us=4)
            for key, bad in (("p50_us", -1), ("p95_us", None), ("p99_us", 2),
                             ("p95_us", True), ("p99_us", float("inf")), ("p50_us", 3.1),
                             ("iterations", 0), ("requests", 79), ("requests", 81)):
                broken = copy.deepcopy(data)
                if bad is None:
                    del broken["benchmarks"][0][key]
                else:
                    broken["benchmarks"][0][key] = bad
                with self.subTest(case=case, key=key, bad=bad), self.assertRaises(ValueError):
                    compare.observations(broken, 2)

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

    def test_timer_scaling_preserves_the_shared_wait(self):
        for scenario in ("timer_batch", "timer_spread"):
            timer = compare.observations(timer_document(scenario.removeprefix("timer_")), 2)
            runs = {label: [timer, timer] for label in ("ACE", "Asio")}
            with self.subTest(scenario=scenario):
                self.assertIn("| — | — | 1.000 |", compare.report(compare.combine(runs, 2, 1)))

        # A registration followed by cancellation has no shared sleep.
        timer = compare.observations(timer_document("churn"), 2)
        runs = {label: [timer, timer] for label in ("ACE", "Asio")}
        self.assertNotIn("| — | — |", compare.report(compare.combine(runs, 2, 1)))

    def test_external_post_reports_the_wakeup_separately_from_the_pending_timer(self):
        data = document(batch=16, name="bm_pair_timer_post/real_time")
        for i, row in enumerate(data["benchmarks"]):
            row.update(mean_post_ns=4000 + i * 200, max_post_ns=10000)
        parsed = compare.observations(data, 2)
        runs = {label: [parsed, parsed] for label in ("ACE", "Asio")}
        report = compare.report(compare.combine(runs, 2, 1))
        self.assertIn("| — | — | 1.000 |", report)
        self.assertIn("4100.000 [4000.000..4200.000]", report)
        for key, invalid in (("batch", 1), ("mean_post_ns", 10001),
                             ("max_post_ns", -1), ("name", "bm_pair_timer_post/16/real_time")):
            broken = copy.deepcopy(data)
            for row in broken["benchmarks"]:
                row[key] = invalid
            with self.subTest(key=key), self.assertRaises(ValueError):
                compare.observations(broken, 2)

    def test_timer_metrics_keep_nanoseconds_and_report_each_side(self):
        data = timer_document()
        # Counter names already carry ns, independently of the elapsed-time unit.
        for row in data["benchmarks"]:
            row["time_unit"] = "us"
        timer = compare.observations(data, 2)
        churn = compare.observations(timer_document("churn"), 2)
        timer.update(churn)
        asio = copy.deepcopy(timer)
        for group in asio.values():
            for key, values in group["metrics"].items():
                group["metrics"][key] = [value * 2 for value in values]
        runs = {"ACE": [timer, timer], "Asio": [asio, asio]}
        merged = compare.combine(runs, 2, 1)
        self.assertEqual(merged["bm_pair_timer_batch/8192/real_time"]["metrics"]
                         ["mean_late_ns"]["ACE"], [10, 12, 10, 12])
        text = compare.report(merged)
        self.assertIn("11.000 [10.000..12.000]", text)
        self.assertIn("22.000 [20.000..24.000]", text)
        self.assertIn("33.000 [30.000..36.000]", text)
        self.assertIn("66.000 [60.000..72.000]", text)
        self.assertIn("The ACE marker yields once", text)
        self.assertIn("44.000 [40.000..48.000]", text)
        self.assertIn("high-water mark", text)
        self.assertIn("coroutine dispatch", text)
        self.assertIn("excluding drain", text)

    def test_timer_lateness_lists_both_uniform_and_spread_populations(self):
        parsed = compare.observations(timer_document("batch", 128), 2)
        parsed.update(compare.observations(timer_document("spread", 128), 2))
        runs = {label: [parsed, parsed] for label in ("ACE", "Asio")}
        report = compare.report(compare.combine(runs, 2, 1))
        lateness = report.split("## Timer lateness", 1)[1]
        for scenario in ("batch", "spread"):
            self.assertIn(f"bm_pair_timer_{scenario}/128/real_time | 11.000", lateness)

    def test_timer_metrics_reject_missing_invalid_and_inconsistent_values(self):
        for kind, metric in (("batch", "mean_late_ns"), ("spread", "max_late_ns"),
                             ("churn", "arm_ns"), ("churn", "cancel_ns")):
            for value in (None, True, "1", -1, float("nan"), float("inf")):
                data = timer_document(kind)
                if value is None:
                    del data["benchmarks"][0][metric]
                else:
                    data["benchmarks"][0][metric] = value
                with self.subTest(kind=kind, metric=metric, value=value), self.assertRaises(ValueError):
                    compare.observations(data, 2)
        data = timer_document()
        data["benchmarks"][0]["mean_late_ns"] = 31
        with self.assertRaises(ValueError):
            compare.observations(data, 2)

    def test_timer_names_require_matching_population(self):
        for suffix in ("", "/real_time", "/0/real_time", "/-1/real_time",
                       "/8192/extra", "/8192/real_time/extra", "/128/real_time"):
            data = timer_document()
            for row in data["benchmarks"]:
                row["name"] = "bm_pair_timer_batch" + suffix
            with self.subTest(suffix=suffix), self.assertRaises(ValueError):
                compare.observations(data, 2)

    def test_timer_metrics_accept_zero_and_require_complete_process_samples(self):
        data = timer_document()
        for row in data["benchmarks"]:
            row.update(mean_late_ns=0, max_late_ns=0)
        parsed = compare.observations(data, 2)
        broken = copy.deepcopy(parsed)
        broken["bm_pair_timer_batch/8192/real_time"]["metrics"]["mean_late_ns"].pop()
        with self.assertRaises(ValueError):
            compare.combine({"ACE": [parsed, parsed], "Asio": [broken, parsed]}, 2, 1)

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
