#!/usr/bin/env python3
"""Summarize and plot exact matched high-unique-QNAME taxstats runs."""

import csv
import json
from pathlib import Path
from statistics import median

import matplotlib

matplotlib.use("Agg")
import matplotlib.pyplot as plt


ROOT = Path(__file__).resolve().parent
RUNS = (ROOT, ROOT / "repeat")
METRICS = (
    ("wall_seconds", "Wall time (s)", 1.0),
    ("cpu_seconds", "CPU time (s)", 1.0),
    ("peak_rss_bytes", "Peak RSS (GiB)", 1 / 2**30),
)
COLORS = {"baseline": "#68737D", "rewrite": "#236A83"}


def load():
    records = []
    reference = json.loads((ROOT / "setup.json").read_text())
    fixture = json.loads((ROOT / "fixture_manifest.json").read_text())
    repeat_fixture = json.loads((ROOT / "repeat_fixture_manifest.json").read_text())
    for key in ("source_sha256", "output_sha256", "source_records",
                "output_records_verified", "output_bytes", "qname_rule"):
        if fixture[key] != repeat_fixture[key]:
            raise ValueError(f"different BAM fixture: {key}")
    for run in RUNS:
        setup = json.loads((run / "setup.json").read_text())
        for key in ("binaries", "threads", "memory_limit", "minreads",
                    "ksize", "taxonomy"):
            if setup[key] != reference[key]:
                raise ValueError(f"different benchmark setting: {run}: {key}")
        if setup["inputs"]["unique"]["bytes"] != fixture["output_bytes"]:
            raise ValueError(f"different input size: {run}")
        pairs = json.loads((run / "pairs.json").read_text())
        with (run / "decoded_manifest.tsv").open(newline="") as stream:
            manifest = list(csv.DictReader(stream, delimiter="\t"))
        if len(manifest) != 6 * len(pairs):
            raise ValueError(f"incomplete output comparisons: {run}")
        if not all(row["equal"].lower() == "true" and
                   row["baseline_sha256"] == row["rewrite_sha256"] and
                   row["baseline_rows"] == row["rewrite_rows"]
                   for row in manifest):
            raise ValueError(f"decoded output mismatch: {run}")
        if not all(row["decoded_output_equal"] for row in pairs):
            raise ValueError(f"pair mismatch: {run}")
        records.extend(pairs)
    if len(records) != 3:
        raise ValueError("expected exactly three matched pairs")
    return records


def summarize(records):
    summary = {"alignments": 8189896, "unique_qnames": 8189896,
               "matched_pairs": len(records), "decoded_files_equal": 18}
    for metric, _, scale in METRICS:
        for version in ("baseline", "rewrite"):
            values = [row[f"{version}_{metric}"] * scale for row in records]
            summary[f"{version}_{metric}_median"] = median(values)
            summary[f"{version}_{metric}_min"] = min(values)
            summary[f"{version}_{metric}_max"] = max(values)
        changes = [100 * (row[f"rewrite_{metric}"] /
                          row[f"baseline_{metric}"] - 1) for row in records]
        summary[f"paired_{metric}_change_pct_median"] = median(changes)
        summary[f"paired_{metric}_change_pct_min"] = min(changes)
        summary[f"paired_{metric}_change_pct_max"] = max(changes)
    with (ROOT / "summary.tsv").open("w", newline="") as stream:
        writer = csv.DictWriter(stream, fieldnames=list(summary), delimiter="\t")
        writer.writeheader()
        writer.writerow(summary)
    return summary


def plot(summary):
    plt.rcParams.update({
        "font.family": "DejaVu Sans", "font.size": 9,
        "axes.spines.top": False, "axes.spines.right": False,
        "savefig.dpi": 300, "pdf.fonttype": 42,
    })
    fig, axes = plt.subplots(1, 3, figsize=(7.1, 2.8), constrained_layout=True)
    for index, (axis, (metric, ylabel, _)) in enumerate(zip(axes, METRICS)):
        for version, x, label in (("baseline", -0.19, "Current dev2"),
                                  ("rewrite", 0.19, "Rewrite")):
            middle = summary[f"{version}_{metric}_median"]
            low = summary[f"{version}_{metric}_min"]
            high = summary[f"{version}_{metric}_max"]
            axis.bar(x, middle, width=0.36, color=COLORS[version],
                     edgecolor="none", label=label if index == 0 else None)
            axis.errorbar(x, middle, yerr=[[middle - low], [high - middle]],
                          color="#20272B", fmt="none", capsize=2,
                          linewidth=0.9)
        axis.set_xlim(-0.55, 0.55)
        axis.set_xticks([])
        axis.set_ylabel(ylabel)
        axis.set_ylim(bottom=0)
        axis.set_title(chr(65 + index), loc="left", fontweight="bold")
        axis.tick_params(axis="both", length=3)
    handles, labels = axes[0].get_legend_handles_labels()
    fig.legend(handles, labels, loc="upper center", ncol=2,
               bbox_to_anchor=(0.5, 1.09), frameon=False)
    for suffix in ("png", "pdf"):
        fig.savefig(ROOT / f"performance.{suffix}", bbox_inches="tight")
    plt.close(fig)


def main():
    records = load()
    summary = summarize(records)
    plot(summary)
    print(f"summarized {len(records)} pairs and 18 equal decoded outputs")


if __name__ == "__main__":
    main()
