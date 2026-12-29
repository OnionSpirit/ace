#!/usr/bin/env python3
"""Run independent Google Benchmark executables in ABBA order and compare batches."""

import argparse
import datetime as dt
import hashlib
import json
import math
import os
from pathlib import Path
import platform
import re
import statistics
import subprocess
import sys
import uuid

SCALE_NS = {"ns": 1, "us": 1_000, "ms": 1_000_000, "s": 1_000_000_000}
APPLICATIONS = {"bm_pair_" + key for key in
                ("rpc", "rpc_scatter", "rpc_file", "pipeline", "fanout", "transaction", "deadline", "file_read")}
PERCENTILES = ("p50_us", "p95_us", "p99_us")
TIMER_METRICS = {
    "batch": ("mean_late_ns", "max_late_ns"),
    "spread": ("mean_late_ns", "max_late_ns"),
    "churn": ("arm_ns", "cancel_ns"),
    "post": ("mean_post_ns", "max_post_ns"),
}


def timer_kind(name):
    """Recognize population-scaled timer names without changing the original timer pair."""
    root = name.split("/", 1)[0].removeprefix("bm_pair_timer_")
    if not name.startswith("bm_pair_timer_") or root not in TIMER_METRICS:
        return None
    if name == "bm_pair_timer_post/real_time":
        return "post", 16
    match = re.fullmatch(r"bm_pair_timer_(batch|spread|churn)/([1-9][0-9]*)/real_time", name)
    if not match:
        raise ValueError(f"{name}: invalid timer population name")
    return match.group(1), int(match.group(2))


def request_metrics(row, name, batch):
    """Require one timed observation per completed logical request."""
    iterations, requests = row.get("iterations"), row.get("requests")
    if (type(iterations) is not int or iterations <= 0 or type(requests) not in (int, float)
            or requests != iterations * batch):
        raise ValueError(f"{name}: request count differs from measured work")
    values = {}
    previous = 0
    for metric in PERCENTILES:
        value = row.get(metric)
        if type(value) not in (int, float) or not math.isfinite(value) or value < previous:
            raise ValueError(f"{name}: missing, invalid or unordered {metric}")
        values[metric] = previous = value
    return values


def observations(document, repetitions):
    """Validate one process; aggregate rows never count as observations."""
    groups = {}
    rows = document.get("benchmarks")
    if not isinstance(rows, list):
        raise ValueError("Missing benchmarks array")
    for row in rows:
        if row.get("run_type") == "aggregate":
            continue
        name = row.get("name")
        if not isinstance(name, str) or not name:
            raise ValueError("Missing benchmark name")
        if row.get("error_occurred") or row.get("error_message") or row.get("skipped"):
            raise ValueError(f"{name}: error or skipped benchmark")
        if row.get("run_type", "iteration") != "iteration":
            raise ValueError(f"{name}: unsupported row type")
        batch, elapsed, unit = row.get("batch"), row.get("real_time"), row.get("time_unit")
        if isinstance(batch, bool) or not isinstance(batch, (int, float)):
            raise ValueError(f"{name}: missing numeric batch counter")
        if not math.isfinite(batch) or batch <= 0 or int(batch) != batch:
            raise ValueError(f"{name}: invalid batch counter")
        timer = timer_kind(name)
        metrics = {}
        if name.split("/", 1)[0] in APPLICATIONS:
            metrics = request_metrics(row, name, batch)
        if timer:
            kind, population = timer
            if batch != population:
                raise ValueError(f"{name}: batch differs from timer population")
            for metric in TIMER_METRICS[kind]:
                value = row.get(metric)
                if isinstance(value, bool) or not isinstance(value, (int, float)):
                    raise ValueError(f"{name}: missing numeric {metric}")
                if not math.isfinite(value) or value < 0:
                    raise ValueError(f"{name}: invalid {metric}")
                metrics[metric] = value
            first, second = TIMER_METRICS[kind]
            if kind != "churn" and metrics[first] > metrics[second]:
                raise ValueError(f"{name}: mean latency exceeds its maximum")
        if isinstance(elapsed, bool) or not isinstance(elapsed, (int, float)):
            raise ValueError(f"{name}: missing real_time")
        if not math.isfinite(elapsed) or elapsed <= 0 or unit not in SCALE_NS:
            raise ValueError(f"{name}: invalid real_time or time_unit")
        index = row.get("repetition_index", 0 if repetitions == 1 else None)
        if type(index) is not int or index < 0 or index >= repetitions:
            raise ValueError(f"{name}: invalid/missing repetition_index")
        if row.get("repetitions", repetitions) != repetitions:
            raise ValueError(f"{name}: unexpected repetition count")
        group = groups.setdefault(name, {"batch": int(batch), "unit": unit, "samples": {},
                                         "metrics": {key: {} for key in metrics}})
        if group["batch"] != batch or group["unit"] != unit:
            raise ValueError(f"{name}: inconsistent batch or unit")
        if index in group["samples"]:
            raise ValueError(f"{name}: duplicate repetition {index}")
        group["samples"][index] = elapsed * SCALE_NS[unit]
        for key, value in metrics.items():
            group["metrics"][key][index] = value
    if not groups:
        raise ValueError("No valid benchmark observations")
    for name, group in groups.items():
        if len(group["samples"]) != repetitions:
            raise ValueError(f"{name}: missing repetitions")
        group["samples"] = list(group["samples"].values())
        group["metrics"] = {key: list(values.values()) for key, values in group["metrics"].items()}
    return groups


def combine(runs, repetitions, rounds):
    """Require every process to contain identical names, batches and units."""
    expected_runs = rounds * 2
    if set(runs) != {"ACE", "Asio"}:
        raise ValueError("Both ACE and Asio runs are required")
    if any(len(side) != expected_runs for side in runs.values()):
        raise ValueError("Missing or duplicate process runs")
    reference = runs["ACE"][0]
    if not reference:
        raise ValueError("Empty benchmark selection")
    merged = {name: {"batch": group["batch"], "ACE": [], "Asio": [],
                     "metrics": {key: {"ACE": [], "Asio": []} for key in group["metrics"]}}
              for name, group in reference.items()}
    for label, processes in runs.items():
        for process in processes:
            if set(process) != set(reference):
                raise ValueError(f"{label}: benchmark names differ between processes")
            for name, group in process.items():
                if (group["batch"], group["unit"]) != (reference[name]["batch"], reference[name]["unit"]):
                    raise ValueError(f"{name}: paired batch or time units differ")
                if len(group["samples"]) != repetitions:
                    raise ValueError(f"{name}: observation count differs")
                if set(group["metrics"]) != set(reference[name]["metrics"]):
                    raise ValueError(f"{name}: paired metric names differ")
                for key, values in group["metrics"].items():
                    if len(values) != repetitions:
                        raise ValueError(f"{name}: {key} observation count differs")
                    merged[name]["metrics"][key][label].extend(values)
                merged[name][label].extend(group["samples"])
    return merged


def report(data):
    """Format all raw repetition observations, normalized to one logical operation."""
    lines = ["# ACE / Boost.Asio comparison", "",
             "Values are median [min..max] over process repetitions. Batch times are in ns.",
             "Batch = one Google Benchmark iteration. An op is one logical workload operation.",
             "Concurrent timers are reported only as a batch. Dividing by their count would hide the wait.",
             "Ratio = Asio median / ACE median (>1 means ACE has lower elapsed time).", "",
             "| Benchmark | Batch | Samples/side | ACE ns/batch | Asio ns/batch | ACE ns/op | Asio ns/op | Asio / ACE |",
             "|---|---:|---:|---:|---:|---:|---:|---:|"]
    def cell(values, divisor=1):
        return f"{statistics.median(values) / divisor:.3f} [{min(values) / divisor:.3f}..{max(values) / divisor:.3f}]"
    # Sort populations numerically within each timer workload.
    ordered = sorted(data.items(), key=lambda item: (item[0].split("/")[0], item[1]["batch"], item[0]))
    for name, group in ordered:
        ace, asio, batch = group["ACE"], group["Asio"], group["batch"]
        if not ace or not asio or len(ace) != len(asio):
            raise ValueError(f"{name}: empty or unequal samples")
        ratio = statistics.median(asio) / statistics.median(ace)
        escaped = name.replace("|", "\\|").replace("\n", " ")
        timer = name.split("/", 1)[0] in {
            "bm_pair_timer", "bm_pair_timer_batch", "bm_pair_timer_spread", "bm_pair_timer_post"
        }
        overlapping = timer or "p99_us" in group["metrics"]
        per_op = "— | —" if overlapping else f"{cell(ace, batch)} | {cell(asio, batch)}"
        lines.append(f"| {escaped} | {batch} | {len(ace)} | {cell(ace)} | {cell(asio)} | {per_op} | {ratio:.3f} |")
    if not data:
        raise ValueError("Empty report")
    apps = [(name, g) for name, g in ordered if "p99_us" in g["metrics"]]
    if apps:
        lines += ["", "## Application throughput and latency", "",
                  "Each repetition reports its own request percentiles in microseconds. "
                  "The table summarizes those percentiles across repetitions. "
                  "Rates use completed logical operations per wall-clock second, including batch overhead. "
                  "Overlapping requests have separate latency measurements.", "",
                  "| Benchmark | Runtime | Operations/s | p50 µs | p95 µs | p99 µs |",
                  "|---|---|---:|---:|---:|---:|"]
        for name, group in apps:
            for side in ("ACE", "Asio"):
                rates = [1e9 * group["batch"] / elapsed for elapsed in group[side]]
                values = [cell(group["metrics"][key][side]) for key in PERCENTILES]
                lines.append(f"| {name} | {side} | {cell(rates)} | " + " | ".join(values) + " |")
    def metrics_table(keys, title, description, columns):
        first, second = keys
        rows = [(name, group["metrics"]) for name, group in ordered if first in group.get("metrics", {})]
        if not rows:
            return
        lines.extend(["", f"## {title}", "", description, "",
                      f"| Benchmark | ACE {columns[0]} ns | Asio {columns[0]} ns | ACE {columns[1]} ns | Asio {columns[1]} ns |",
                      "|---|---:|---:|---:|---:|"])
        for name, metrics in rows:
            lines.append(f"| {name} | {cell(metrics[first]['ACE'])} | {cell(metrics[first]['Asio'])} | "
                         f"{cell(metrics[second]['ACE'])} | {cell(metrics[second]['Asio'])} |")

    maxima = "Each maximum is the high-water mark within one repetition. Its median and range summarize those maxima."
    metrics_table(TIMER_METRICS["batch"], "Timer lateness",
                  "Values are ns per timer after its requested deadline, including scheduling delay. " + maxima,
                  ("mean", "maximum"))
    metrics_table(TIMER_METRICS["churn"], "Timer registration and cancellation",
                  "Values are ns per timer. Arm covers event-loop entry through the cancellation marker, "
                  "including coroutine dispatch and timer registration. The ACE marker yields once so a failed registration "
                  "can report its error before cancellation. Cancel covers cancellation requests, "
                  "excluding drain. Total batch timing above includes creation, scheduling and completion drain.",
                  ("arm", "cancel"))
    metrics_table(TIMER_METRICS["post"], "External submission during a timer wait",
                  "Values are ns from remote submission to coroutine entry. Batch time includes the 10 ms wait. " + maxima,
                  ("mean", "maximum"))
    return "\n".join(lines) + "\n"


def timestamp():
    return dt.datetime.now(dt.timezone.utc).isoformat()


def binary_info(path):
    path = Path(path).resolve(strict=True)
    if not path.is_file() or not os.access(path, os.X_OK):
        raise ValueError(f"Not an executable file: {path}")
    digest = hashlib.sha256()
    with path.open("rb") as stream:
        for chunk in iter(lambda: stream.read(1024 * 1024), b""):
            digest.update(chunk)
    return {"path": str(path), "sha256": digest.hexdigest(), "size": path.stat().st_size}


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--ace", default="build-bench/ace_pairs")
    parser.add_argument("--asio", default="build-bench/asio_pairs")
    parser.add_argument("--out", type=Path, default=Path("pair-results"))
    parser.add_argument("--min-time", type=float, default=0.1)
    parser.add_argument("--repetitions", type=int, default=5)
    parser.add_argument("--rounds", type=int, default=1)
    parser.add_argument("--filter", default="^bm_pair_")
    args = parser.parse_args(argv)
    if not math.isfinite(args.min_time) or args.min_time <= 0 or args.repetitions < 1 or args.rounds < 1:
        parser.error("min-time, repetitions and rounds must be positive")
    try:
        re.compile(args.filter)
        binaries = {"ACE": binary_info(args.ace), "Asio": binary_info(args.asio)}
    except (ValueError, OSError, re.error) as error:
        parser.error(str(error))
    folder = args.out / (dt.datetime.now(dt.timezone.utc).strftime("%Y%m%dT%H%M%SZ-") + uuid.uuid4().hex[:8])
    folder.mkdir(parents=True, exist_ok=False)
    manifest = {"started": timestamp(), "status": "running", "cwd": os.getcwd(),
                "options": {**vars(args), "out": str(args.out)}, "binaries": binaries,
                "versions": {"python": platform.python_version(), "platform": platform.platform()},
                "cpu_affinity": sorted(os.sched_getaffinity(0)) if hasattr(os, "sched_getaffinity") else None,
                "runs": []}
    def save():
        (folder / "manifest.json").write_text(json.dumps(manifest, indent=2) + "\n")
    save()
    runs = {"ACE": [], "Asio": []}
    try:
        for round_index in range(args.rounds):
            for position, label in enumerate(("ACE", "Asio", "Asio", "ACE")):
                stem = f"round-{round_index + 1:02d}-{position + 1}-{label.lower()}"
                output = folder / (stem + ".json")
                command = [binaries[label]["path"], f"--benchmark_filter={args.filter}",
                           f"--benchmark_min_time={args.min_time}s", f"--benchmark_repetitions={args.repetitions}",
                           "--benchmark_report_aggregates_only=false", f"--benchmark_out={output.resolve()}",
                           "--benchmark_out_format=json"]
                entry = {"round": round_index + 1, "position": position + 1, "side": label,
                         "command": command, "started": timestamp(), "json": output.name}
                manifest["runs"].append(entry)
                save()
                with (folder / (stem + ".stdout.txt")).open("w") as stdout, (folder / (stem + ".stderr.txt")).open("w") as stderr:
                    completed = subprocess.run(command, stdout=stdout, stderr=stderr, check=False)
                entry.update(returncode=completed.returncode, finished=timestamp())
                save()
                if completed.returncode != 0:
                    raise ValueError(f"{stem}: process exited {completed.returncode}; see stderr")
                document = json.loads(output.read_text())
                entry["context"] = document.get("context", {})
                runs[label].append(observations(document, args.repetitions))
                save()
        markdown = report(combine(runs, args.repetitions, args.rounds))
        (folder / "report.md").write_text(markdown)
        manifest["status"] = "complete"
        print(markdown)
        print(f"Saved to {folder.resolve()}")
        return 0
    except (ValueError, OSError, KeyError, TypeError) as error:
        manifest.update(status="failed", error=str(error))
        (folder / "report.md").write_text(f"Comparison failed: {error}\n\nSee manifest.json and raw process output.\n")
        print(f"Comparison failed: {error}\nArtifacts: {folder.resolve()}", file=sys.stderr)
        return 1
    finally:
        manifest["finished"] = timestamp()
        save()


if __name__ == "__main__":
    sys.exit(main())
