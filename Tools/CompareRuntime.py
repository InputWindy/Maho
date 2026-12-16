"""Compare two Runtime DLLs with the same benchmark and Core in alternating processes."""

import argparse
import csv
import hashlib
import json
from pathlib import Path
from statistics import median
import subprocess
import sys
from typing import NamedTuple


SHAPES = ("single", "wide", "chain", "fork", "coarse", "medium", "fine", "ranges")
MODES = ("Direct", "Core", "SubmitCpu", "Plan", "Graph")
COLUMNS = ("workers,capacity,warmup,sample,shape,mode,nodes,words,rounds,advance_ns,submit_ns,"
           "retire_ns,total_ns,allocs,frees,live_delta,peak_bytes,busy,completed,explored,digest,stats").split(",")
FILES = ("MahoRuntimeBench.exe", "MahoCore.dll", "MahoRuntime.dll")
SIDES = ("baseline", "candidate")


class Observation(NamedTuple):
    advance_ns: int
    submit_ns: int
    retire_ns: int
    total_ns: int
    allocs: int
    frees: int
    live_delta: int
    peak_bytes: int
    busy: int
    explored: int


def arguments():
    parser = argparse.ArgumentParser(
        description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter,
        epilog="""Each pair starts two independent processes, alternating AB and BA for each profile.
All modes must agree on every shape/sample digest, even across profiles. Warmup is excluded.
Each measured total is submit + retire. Advance is separate. Times are nanoseconds.
Percentiles use nearest rank, retaining every sample. Pooled rates divide sample or node
counts by summed measured time. Plan counts planned nodes, not executed work.
Memory counters require stats=1. Allocations and frees count calls per sample, live_delta
is bytes, and peak_bytes is the running high water mark of that process.
Paired improvement = 100 * (baseline p50 - candidate p50) / baseline p50.
The comparison reports the median of pair improvements and counts strict wins.
Zero-duration samples are retained. A zero denominator leaves the corresponding
rate or improvement blank. If any pair is undefined its group median is blank.
Output includes raw/*.csv, runs.csv, summary.csv, pairs.csv, comparison.csv and manifest.json.
Only a complete manifest identifies a successful comparison.""")
    for name in (*SIDES, "out"):
        parser.add_argument("--" + name, type=Path, required=True,
                            help="new or empty results directory" if name == "out" else "binary directory")
    parser.add_argument("--pairs", type=int, default=6)
    parser.add_argument("--samples", type=int, default=150)
    parser.add_argument("--warmup", type=int, default=20)
    parser.add_argument("--profiles", default="1:8,4:64,12:256", help="workers:capacity, separated by commas")
    parser.add_argument("--timeout", type=int, default=300, help="seconds per process")
    args = parser.parse_args()
    if min(args.pairs, args.samples, args.timeout) <= 0 or args.warmup < 0:
        parser.error("pairs, samples and timeout must be positive and warmup nonnegative")
    try:
        args.profiles = [tuple(map(int, p.split(":"))) for p in args.profiles.split(",")]
    except ValueError:
        parser.error("expected worker:capacity pairs")
    if any(len(p) != 2 or min(p) < 1 for p in args.profiles) or len(set(args.profiles)) != len(args.profiles):
        parser.error("profiles must be distinct positive worker:capacity pairs")
    return args


def identify(directories):
    hashes = {}
    for side, directory in directories.items():
        hashes[side] = {}
        for name in FILES:
            binary = directory / name
            if not binary.is_file() or not binary.stat().st_size:
                raise ValueError(f"{side} missing or empty {name}")
            hashes[side][name] = hashlib.sha256(binary.read_bytes()).hexdigest()
    for name in FILES[:2]:
        if hashes["baseline"][name] != hashes["candidate"][name]:
            raise ValueError(f"mismatched {name}")
    return hashes


def groups():
    return {(shape, mode): [] for shape in SHAPES for mode in MODES}


def read_samples(path, profile, args, digests, layouts):
    data = groups()
    with path.open(encoding="utf-8", newline="") as stream:
        reader = csv.DictReader(stream, strict=True)
        if reader.fieldnames != COLUMNS:
            raise ValueError(f"{path.name} wrong header")
        for row in reader:
            where = f"{path.name} row {reader.line_num}"
            shape, mode = row.pop("shape"), row.pop("mode")
            samples = data.get((shape, mode))
            if samples is None or None in row:
                raise ValueError(f"{where} unknown group or extra field")
            try:
                values = {k: int(v) for k, v in row.items()}
            except (TypeError, ValueError):
                raise ValueError(f"{where} invalid integer") from None
            if any(v < 0 and k != "live_delta" for k, v in values.items()):
                raise ValueError(f"{where} negative counter")
            sample = values["sample"]
            if ((values["workers"], values["capacity"]) != profile or values["warmup"] != args.warmup
                    or sample != len(samples) or sample >= args.samples or values["stats"] != 1):
                raise ValueError(f"{where} wrong configuration, sample order or stats")
            layout = values["nodes"], values["words"], values["rounds"]
            if (min(layout) < 1 or layout != layouts.setdefault(shape, layout)
                    or values["completed"] != values["nodes"]):
                raise ValueError(f"{where} inconsistent work or missing completion")
            if values["total_ns"] != values["submit_ns"] + values["retire_ns"]:
                raise ValueError(f"{where} invalid total time")
            digest = values["digest"]
            if digest >= 1 << 64 or digest != digests.setdefault((shape, sample), digest):
                raise ValueError(f"{where} digest mismatch at {shape}/{mode} sample {sample}")
            samples.append(Observation(*(values[k] for k in Observation._fields)))
    if any(len(samples) != args.samples for samples in data.values()):
        raise ValueError(f"{path.name} incomplete matrix")
    return data


def summarize(rows, layout):
    n = len(rows)
    nodes, words, rounds = layout
    result = dict(samples=n, nodes=nodes, words=words, rounds=rounds)
    for name in ("advance_ns", "submit_ns", "retire_ns", "total_ns", "allocs", "frees", "live_delta"):
        values = sorted(getattr(row, name) for row in rows)
        for pct in (50, 95, 99):
            result[f"{name}_p{pct}"] = values[(pct * n + 99) // 100 - 1]
        result[f"{name}_max"] = values[-1]
    elapsed = sum(r.total_ns for r in rows)
    result.update(samples_per_s=n * 1e9 / elapsed if elapsed else None,
                  nodes_per_s=n * nodes * 1e9 / elapsed if elapsed else None,
                  peak_bytes_max=max(r.peak_bytes for r in rows))
    for name in ("allocs", "frees", "busy", "explored"):
        result[name + "_mean"] = sum(getattr(r, name) for r in rows) / n
    return result


def save_rows(path, rows):
    with path.open("x", encoding="utf-8", newline="") as out:
        writer = csv.DictWriter(out, fieldnames=list(rows[0]), lineterminator="\n")
        writer.writeheader()
        writer.writerows(rows)


def benchmark(executable, folder, label, profile, args):
    filename = label + ".csv"
    command = [str(executable), f"--workers={profile[0]}", f"--capacity={profile[1]}",
               f"--samples={args.samples}", f"--warmup={args.warmup}", f"--out={filename}"]
    try:
        result = subprocess.run(command, cwd=folder, timeout=args.timeout, stdout=subprocess.DEVNULL,
                                stderr=subprocess.DEVNULL, stdin=subprocess.DEVNULL)
    except subprocess.TimeoutExpired:
        raise ValueError(f"{label} timeout after {args.timeout}s") from None
    if result.returncode:
        raise ValueError(f"{label} failed with exit code {result.returncode}")
    return folder / filename


def compare(args):
    directories = {side: getattr(args, side).resolve() for side in SIDES}
    hashes = identify(directories)
    if args.out.exists() and any(args.out.iterdir()):
        raise ValueError("output directory must be empty")
    raw = args.out / "raw"
    raw.mkdir(parents=True)
    manifest = dict(status="running", sha256=hashes, profiles=args.profiles, pairs=args.pairs,
                    samples=args.samples, warmup=args.warmup, timeout_seconds=args.timeout,
                    shapes=SHAPES, modes=MODES, order="A=baseline B=candidate")
    index = args.out / "manifest.json"
    index.write_bytes((json.dumps(manifest, indent=2) + "\n").encode("utf-8"))
    runs, aggregate, pairs, comparison = [], [], [], []
    digests, layouts = {}, {}
    for profile in args.profiles:
        workers, capacity = profile
        pooled = {side: groups() for side in SIDES}
        improvements = groups()
        for pair in range(1, args.pairs + 1):
            order = "AB" if pair % 2 else "BA"
            tag = f"w{workers}-c{capacity}-p{pair:02d}"
            print(tag, order, flush=True)
            medians = {side: {} for side in SIDES}
            for side in (SIDES if order == "AB" else SIDES[::-1]):
                file = benchmark(directories[side] / FILES[0], raw, f"{tag}-{side}", profile, args)
                for key, rows in read_samples(file, profile, args, digests, layouts).items():
                    pooled[side][key].extend(rows)
                    stats = summarize(rows, layouts[key[0]])
                    medians[side][key] = stats["total_ns_p50"]
                    runs.append(dict(workers=workers, capacity=capacity, pair=pair, order=order,
                                     side=side, file=file.name, shape=key[0], mode=key[1], **stats))
            for key, values in improvements.items():
                a, b = (medians[side][key] for side in SIDES)
                values.append((a - b, 100 * (a - b) / a if a else None))
                pairs.append(dict(workers=workers, capacity=capacity, pair=pair, order=order, shape=key[0],
                                  mode=key[1], baseline_ns_p50=a, candidate_ns_p50=b, improvement_pct=values[-1][1]))
        for key, values in improvements.items():
            group = dict(workers=workers, capacity=capacity, shape=key[0], mode=key[1])
            for side in SIDES:
                aggregate.append(dict(**group, side=side, **summarize(pooled[side][key], layouts[key[0]])))
            deltas, percentages = zip(*values)
            comparison.append(dict(**group, pairs=len(values), wins=sum(x > 0 for x in deltas),
                                   ties=deltas.count(0), undefined=percentages.count(None),
                                   median_improvement_pct=None if None in percentages else median(percentages)))
    if identify(directories) != hashes:
        raise ValueError("a binary changed during the comparison")
    for name, records in (("runs", runs), ("summary", aggregate), ("pairs", pairs), ("comparison", comparison)):
        save_rows(args.out / (name + ".csv"), records)
    manifest.update(status="complete", processes=len(args.profiles) * args.pairs * 2,
                    verified_rows=len(runs) * args.samples)
    index.write_bytes((json.dumps(manifest, indent=2) + "\n").encode("utf-8"))


if __name__ == "__main__":
    try:
        compare(arguments())
    except (ValueError, csv.Error, OSError) as error:
        # Never copy user-supplied machine paths into a diagnostic.
        detail = f"filesystem error {error.errno}" if isinstance(error, OSError) else str(error)
        sys.exit("comparison refused: " + detail)
