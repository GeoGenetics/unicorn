#!/usr/bin/env python3
"""Summarize matched taxstats scaling runs and plot median resource use.

Example:
    python3 plot_scaling.py --run /private/tmp/unicorn_taxstats_scaling_A \
        --run /private/tmp/unicorn_taxstats_scaling_B \
        --alignment-count x1=8189896 --alignment-count x2=16379792 \
        --alignment-count x4=32759584 --output-dir .

Each --run directory must contain setup.json, pairs.json, and a decoded
manifest from benchmark_scaling.py. All six decoded outputs must match within
each pair. The figure contains measurements only; methods and limitations are
written to scaling_caption.md.
"""

import argparse
import csv
import json
from collections import defaultdict
from pathlib import Path
from statistics import median

import matplotlib

matplotlib.use("Agg")
import matplotlib.pyplot as plt


METRICS = (
    ("wall_seconds", "Wall time (s)", 1.0),
    ("cpu_seconds", "CPU time (s)", 1.0),
    ("peak_rss_bytes", "Peak RSS (GiB)", 1 / 2**30),
)
COLORS = {"baseline": "#68737D", "rewrite": "#236A83"}


def alignment_arg(raw):
    label, separator, count = raw.partition("=")
    if not separator or not label or not count.isdecimal() or int(count) < 1:
        raise argparse.ArgumentTypeError("use LABEL=POSITIVE_INTEGER")
    return label, int(count)


def sort_label(label):
    if label.startswith("x") and label[1:].isdigit():
        return (0, int(label[1:]), label)
    return (1, 0, label)


def load_runs(paths):
    records = defaultdict(list)
    settings = None
    signatures = {}
    for path in paths:
        setup = json.loads((path / "setup.json").read_text())
        rows = json.loads((path / "pairs.json").read_text())
        with (path / "decoded_manifest.tsv").open(newline="") as stream:
            manifest = list(csv.DictReader(stream, delimiter="\t"))
        if not rows or len(manifest) != 6 * len(rows):
            raise ValueError(f"missing pairs or decoded outputs: {path}")
        if any(row["equal"].lower() != "true" for row in manifest):
            raise ValueError(f"decoded output mismatch: {path}")
        current_settings = {
            key: setup[key] for key in ("threads", "memory_limit", "minreads", "ksize", "taxonomy", "binaries")
        }
        if settings is None:
            settings = current_settings
        elif settings != current_settings:
            raise ValueError(f"benchmark settings or executable hashes differ: {path}")
        for label, signature in setup["inputs"].items():
            if label in signatures and signatures[label] != signature:
                raise ValueError(f"input signature changed for {label}: {path}")
            signatures[label] = signature
        for row in rows:
            if not row["decoded_output_equal"]:
                raise ValueError(f"decoded outputs differ: {path}")
            if row["input"] not in setup["inputs"]:
                raise ValueError(f"unknown input label in {path}")
            records[row["input"]].append(row)
    return records, settings, signatures


def summarize(records, alignment_counts):
    result = []
    for label in sorted(records, key=sort_label):
        rows = records[label]
        if label not in alignment_counts:
            raise ValueError(f"missing --alignment-count for {label}")
        summary = {"input": label, "alignments": alignment_counts[label], "pairs": len(rows),
                   "decoded_outputs_equal": True}
        for metric, _, scale in METRICS:
            for version in ("baseline", "rewrite"):
                values = [float(row[f"{version}_{metric}"]) * scale for row in rows]
                summary[f"{version}_{metric}_median"] = median(values)
                summary[f"{version}_{metric}_min"] = min(values)
                summary[f"{version}_{metric}_max"] = max(values)
            paired_changes = [
                100 * (float(row[f"rewrite_{metric}"]) / float(row[f"baseline_{metric}"]) - 1)
                for row in rows
            ]
            summary[f"paired_{metric}_change_pct_median"] = median(paired_changes)
            summary[f"paired_{metric}_change_pct_min"] = min(paired_changes)
            summary[f"paired_{metric}_change_pct_max"] = max(paired_changes)
        result.append(summary)
    return result


def write_table(summary, destination):
    with destination.open("w", newline="") as stream:
        writer = csv.DictWriter(stream, fieldnames=list(summary[0]), delimiter="\t")
        writer.writeheader()
        writer.writerows(summary)


def plot(summary, output_dir):
    plt.rcParams.update({
        "font.family": "DejaVu Sans",
        "font.size": 9,
        "axes.spines.top": False,
        "axes.spines.right": False,
        "savefig.dpi": 300,
        "pdf.fonttype": 42,
    })
    fig, axes = plt.subplots(1, 3, figsize=(7.1, 2.8), constrained_layout=True)
    centers = list(range(len(summary)))
    width = 0.34
    for panel, (axis, (metric, ylabel, _)) in enumerate(zip(axes, METRICS)):
        for version, offset, legend_label in (
            ("baseline", -width / 2, "Current dev2"),
            ("rewrite", width / 2, "Rewrite"),
        ):
            x_positions = [x + offset for x in centers]
            medians = [row[f"{version}_{metric}_median"] for row in summary]
            lower = [middle - row[f"{version}_{metric}_min"]
                     for middle, row in zip(medians, summary)]
            upper = [row[f"{version}_{metric}_max"] - middle
                     for middle, row in zip(medians, summary)]
            axis.bar(x_positions, medians, width=width,
                     color=COLORS[version], edgecolor="none",
                     label=legend_label if panel == 0 else None)
            axis.errorbar(x_positions, medians, yerr=[lower, upper],
                          color="#20272B", fmt="none", capsize=2,
                          linewidth=0.9)
        axis.set_xticks(centers, [row["input"] for row in summary])
        axis.set_ylabel(ylabel)
        axis.set_ylim(bottom=0)
        axis.set_title(chr(65 + panel), loc="left", fontweight="bold")
        axis.tick_params(axis="both", length=3)
    handles, labels = axes[0].get_legend_handles_labels()
    fig.legend(handles, labels, loc="upper center", ncol=2,
               bbox_to_anchor=(0.5, 1.09), frameon=False)
    for suffix in ("png", "pdf"):
        fig.savefig(output_dir / f"scaling_performance.{suffix}",
                    bbox_inches="tight")
    plt.close(fig)


def write_caption(summary, settings, output_dir, forced_spill):
    counts = ", ".join(f"{row['input']} = {row['alignments']:,}"
                       for row in summary)
    pairs = ", ".join(f"{row['input']} = {row['pairs']}"
                      for row in summary)
    caption = (
        "**Figure.** Taxstats performance on coordinate-sorted Mac BAMs with "
        "distinct synthetic read names. Bars are median measurements; whiskers "
        "span the observed minimum and maximum of matched runs. Panels show "
        "elapsed time (A), user plus system CPU time (B), and peak resident "
        "memory (C). The original BAM contains 8,189,896 alignments; synthetic "
        "copies preserve the other alignment fields and coordinate order while "
        "giving each copy a unique read name. Alignment counts: " + counts +
        ". Paired runs: " + pairs + ". Each run used " +
        f"{settings['threads']} threads, {settings['memory_limit']} soft memory limit, "
        "family/genus/species ranks, minreads = " + str(settings["minreads"]) +
        ", and k = " + str(settings["ksize"]) +
        ". All six decoded outputs per pair matched byte for byte. These inputs "
        "test scaling of the observed taxon/read-name pattern. " +
        ("Every run logged memory-pressure spill; the threshold is not a hard "
         "RSS cap, and private unlinked scratch use was not measured. "
         if forced_spill else
         "No run logged memory-pressure spill. ") +
        "These results do not predict performance on a 1 TB BAM.\n"
    )
    (output_dir / "scaling_caption.md").write_text(caption)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--run", type=Path, action="append", required=True,
                        help="benchmark_scaling.py output directory; repeatable")
    parser.add_argument("--alignment-count", type=alignment_arg,
                        action="append", required=True,
                        help="label=number of BAM alignment records; repeatable")
    parser.add_argument("--output-dir", type=Path, required=True)
    parser.add_argument("--forced-spill", action="store_true",
                        help="caption states every run logged memory-pressure spill")
    args = parser.parse_args()
    if len(set(args.run)) != len(args.run):
        parser.error("duplicate --run directory")
    counts = dict(args.alignment_count)
    if len(counts) != len(args.alignment_count):
        parser.error("duplicate --alignment-count label")
    records, settings, _ = load_runs(args.run)
    if args.forced_spill:
        for path in args.run:
            for result in path.rglob("result.json"):
                log = result.with_name("stderr.log")
                if "RSS spill threshold reached" not in log.read_text():
                    raise ValueError(f"missing spill log in {log}")
    summary = summarize(records, counts)
    args.output_dir.mkdir(parents=True, exist_ok=True)
    write_table(summary, args.output_dir / "scaling_summary.tsv")
    plot(summary, args.output_dir)
    write_caption(summary, settings, args.output_dir, args.forced_spill)
    print(f"Summarized {sum(row['pairs'] for row in summary)} matched pairs across "
          f"{len(summary)} BAM sizes in {args.output_dir}")


if __name__ == "__main__":
    main()
