"""Run paired long contracts with the same baseline test host and two Runtime DLLs."""

import argparse
import csv
import hashlib
import json
from pathlib import Path
import re
import subprocess
import sys


HOST = "MahoEngineContractTests.exe"
RUNTIME = "MahoRuntime.dll"
SIDES = ("baseline", "candidate")
CASES = {
    "Runtime.ComputePressure": [("pressure", 100000)],
    "Runtime.ComputeFairness": ([("fairness", n) for n in (8, 64, 256, 1024, 4096)]
                                + [("transfers", n) for n in (1, 4, 32, 128)]),
}
FIELDS = {
    "pressure": ("requests delivered cancelled failed rejected accepted_jobs retired_jobs "
                 "busy wrong_ticket reordered polls elapsed_ms").split(),
    "fairness": "width short_grant grants polls pumps submit_us advance_us total_us".split(),
    "transfers": "length pumps total_us".split(),
}


def identify(folders):
    hashes = {}
    for side, directory in folders.items():
        hashes[side] = {}
        for name in (HOST, "MahoCore.dll", RUNTIME):
            path = directory / name
            if not path.is_file() or not path.stat().st_size:
                raise ValueError(f"{side} needs a nonempty {name}")
            hashes[side][name] = hashlib.sha256(path.read_bytes()).hexdigest()
    for name in (HOST, "MahoCore.dll"):
        if hashes["baseline"][name] != hashes["candidate"][name]:
            raise ValueError(f"{name} must match across both directories")
    return hashes


def parse(case, text):
    lines = text.splitlines()
    expected = CASES[case]
    if (len(lines) != len(expected) + 2 or lines[0] != f"[ RUN      ] {case}"
            or lines[-1] != f"[       OK ] {case} (failures=0)"):
        raise ValueError(f"{case} incomplete or unsuccessful long contract")
    for (group, size), line in zip(expected, lines[1:-1]):
        parts = line.split()
        fields = FIELDS[group]
        if (len(parts) != 1 + len(fields) or parts[0] != group
                or [p.partition("=")[0] for p in parts[1:]] != fields):
            raise ValueError(f"{group} malformed measurement")
        row = {}
        for field, part in zip(fields, parts[1:]):
            value = part.partition("=")[2]
            time = field.endswith(("_ms", "_us"))
            if not re.fullmatch(r"[0-9]+\.[0-9]{3}" if time else r"[0-9]+", value):
                raise ValueError(f"{group} malformed {field}")
            row[field] = float(value) if time else int(value)
        if row[fields[0]] != size:
            raise ValueError(f"{group} wrong load, expected {size}")
        if group == "pressure":
            if (row["delivered"] != size or row["failed"] != size // 23
                    or row["cancelled"] != size // 19 - size // (19 * 23)
                    or row["accepted_jobs"] != row["retired_jobs"]
                    or not all(row[k] for k in ("accepted_jobs", "busy", "wrong_ticket", "reordered",
                                               "polls", "rejected", "elapsed_ms"))):
                raise ValueError("pressure retirement or coverage mismatch")
        elif group == "fairness":
            if (not 2 <= row["short_grant"] <= size + 1 or row["grants"] != size + 1
                    or not row["polls"] or not row["pumps"]
                    or abs(row["total_us"] - row["advance_us"] - row["submit_us"]) > 0.002):
                raise ValueError("fairness grant or duration mismatch")
        elif not 1 <= row["pumps"] <= size + 1:
            raise ValueError("transfer progress mismatch")
        yield group, row


def execute(host, case, log, timeout):
    try:
        proc = subprocess.run([str(host), case, "--pressure-long"], cwd=log.parent,
                              timeout=timeout, stdin=subprocess.DEVNULL,
                              stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
    except subprocess.TimeoutExpired:
        raise ValueError(f"{log.name} exceeded {timeout}s") from None
    if proc.returncode:
        raise ValueError(f"{log.name} failed with exit code {proc.returncode}")
    # Validate the exact output schema before keeping a transcript. Diagnostics
    # from failing tests can include absolute source paths and are not exported.
    rows = list(parse(case, proc.stdout.decode("ascii", errors="replace")))
    with log.open("xb") as stream:
        stream.write(proc.stdout)
    return rows


def main():
    parser = argparse.ArgumentParser(description=__doc__, epilog=(
        "Use baseline contract binaries on both sides. Each pair uses four processes, "
        "alternating AB/BA. The long run validates 100000 requests, five widths through "
        "4096 and four conversion chains through 128. Only status=complete is a valid run."))
    for name in (*SIDES, "out"):
        parser.add_argument("--" + name, type=Path, required=True,
                            help="new or empty directory" if name == "out" else "binary directory")
    parser.add_argument("--pairs", type=int, default=6)
    parser.add_argument("--timeout", type=int, default=180, help="seconds per process")
    parser.add_argument("--smoke", action="store_true", help="same Runtime only, no performance comparison")
    args = parser.parse_args()
    if args.pairs < 1 or args.timeout < 1:
        parser.error("pairs and timeout must be positive")
    folders = {side: getattr(args, side).resolve() for side in SIDES}
    hashes = identify(folders)
    if (hashes["baseline"][RUNTIME] == hashes["candidate"][RUNTIME]) != args.smoke:
        raise ValueError("comparison requires distinct Runtime hashes, --smoke requires identical ones")
    if args.out.exists() and any(args.out.iterdir()):
        raise ValueError("expected an empty output directory")
    raw = args.out / "raw"
    raw.mkdir(parents=True)
    manifest = dict(status="incomplete", purpose="smoke" if args.smoke else "comparison", sha256=hashes,
                    pairs=args.pairs, order="A=baseline B=candidate", timeout_seconds=args.timeout,
                    cases=list(CASES), flag="--pressure-long")
    index = args.out / "manifest.json"
    with index.open("x", encoding="utf-8", newline="\n") as stream:
        print(json.dumps(manifest, indent=2), file=stream)
    rows = {group: [] for group in FIELDS}
    for pair in range(1, args.pairs + 1):
        order = "AB" if pair % 2 else "BA"
        print(f"pair {pair} {order}", flush=True)
        for side in (SIDES if order == "AB" else SIDES[::-1]):
            for case in CASES:
                log = raw / f"p{pair:02d}-{side}-{case}.log"
                for group, row in execute(folders[side] / HOST, case, log, args.timeout):
                    rows[group].append(dict(pair=pair, order=order, side=side, file=log.name, **row))
    if identify(folders) != hashes:
        raise ValueError("binary changed during the run")
    for group, records in rows.items():
        with (args.out / (group + ".csv")).open("x", encoding="utf-8", newline="") as stream:
            writer = csv.DictWriter(stream, list(records[0]), lineterminator="\n")
            writer.writeheader()
            writer.writerows(records)
    manifest.update(status="complete", processes=args.pairs * 4,
                    rows={group: len(records) for group, records in rows.items()})
    index.write_bytes((json.dumps(manifest, indent=2) + "\n").encode("utf-8"))


if __name__ == "__main__":
    try:
        main()
    except (ValueError, OSError) as error:
        detail = f"filesystem error {error.errno}" if isinstance(error, OSError) else str(error)
        sys.exit("pressure run refused: " + detail)
