"""Two readers of one contact history, docs/CONTACT_IDENTITY_AND_RECOVERY.md §3."""
from collections import Counter
from fractions import Fraction as F
from pathlib import Path
from runpy import run_path
from typing import NamedTuple


motion = run_path(str(Path(__file__).with_name("contact_episodes.py")))
check = motion["check"]
SCOPE = (7, 3)  # actor lifetime, attempt within it. H and V have fixed lifetimes.
ORDERS = ((0, 1), (1, 0))


class Report(NamedTuple):
    scope: tuple
    revision: int
    part: str
    until: F
    count: int
    rows: tuple


def publish(episodes, d, revision):
    serial = Counter()
    starts, blocks = [], []
    for event in sorted(episodes, key=lambda row: row.start):
        serial[event.wall] += 1
        key = event.wall, serial[event.wall]
        if event.start <= d:
            starts.append((key, event.start))
        if event.block is not None:
            blocks.append((key, event.block))
    return (Report(SCOPE, revision, "starts", d, len(starts), tuple(starts)),
            Report(SCOPE, revision, "blocks", F(1), len(blocks), tuple(blocks)))


def deliver(archive, revision, packet):
    # A trusted revision notice selects the readable pair, even before both arrive.
    if (packet.scope == SCOPE and packet.count == len(packet.rows)
            and (packet.part == "starts" or packet.part == "blocks" and packet.until == 1)):
        key = packet.revision, packet.part
        if len(dict(packet.rows)) != packet.count:
            raise ValueError("duplicate episode")
        if key in archive and archive[key] != packet:
            raise ValueError("conflicting payload")
        starts = packet if packet.part == "starts" else archive.get((packet.revision, "starts"))
        blocks = packet if packet.part == "blocks" else archive.get((packet.revision, "blocks"))
        if starts is not None and blocks is not None:
            contacts = dict(starts.rows)
            for episode, time in blocks.rows:
                if time <= starts.until and (episode not in contacts or contacts[episode] > time):
                    raise ValueError("block without a matching earlier or simultaneous contact")
        archive[key] = packet

    starts = archive.get((revision, "starts"))
    blocks = archive.get((revision, "blocks"))
    if blocks is None:
        return None, None, None
    owners = dict(blocks.rows)
    if starts is None:
        return (None if owners else False), (None if ("H", 1) in owners else False), owners
    early = {key for key, t in blocks.rows if t <= starts.until}
    return bool(early), ("H", 1) in early, owners


def expected(case, parts):
    # From fixture construction alone, independent of contact extraction and keys on the wire.
    d, _, j, mode = case
    if 1 not in parts:
        return None, None, None
    owners = {}
    if j == 0:
        owners["H", 1] = d
    elif mode == "catch" and j == -5:
        owners["H", 2] = (3+d)/4
    elif mode in ("catch", "last") and j != -5:
        owners["H", 1] = (1+3*d)/4
    if mode in ("sim", "mid"):
        owners["V", 1] = d if mode == "sim" else (1+d)/2
    if 0 in parts:
        return j == 0 or mode == "sim", j == 0, owners
    has_first = j == 0 or mode in ("catch", "last") and j != -5
    return (None if owners else False), (None if has_first else False), owners


def history(case, data, before, after, totals):
    archive, shown, edits = {}, set(), []
    old = publish(data[case], case[0], 0)
    current = case[:3] + ("none",)
    new = publish(data[current], current[0], 1)
    initial = expected(case, (0, 1))[2]
    trace = [(0, i) for i in before]
    for i in after:
        trace.extend(((1, i), (0, 0), (0, 1), (1, i)))
    for n, (version, part) in enumerate(trace, 1):
        revision = int(n > 2)
        packet = (old, new)[version][part]
        result = deliver(archive, revision, packet)
        present = {i for v, i in trace[:n] if v == revision}
        wanted = expected(current if revision else case, present)
        check(result == wanted, case, trace[:n], result, wanted)
        totals.update(reads=1, unknown=result[0] is None)
        # One whole-step hint per wall. Never use the display as prediction input.
        if result[2] is not None:
            walls = {wall for wall, _ in result[2]}
            edits.extend(("-", w) for w in sorted(shown - walls))
            edits.extend(("+", w) for w in sorted(walls - shown))
            shown = walls
        changes = [("+", w) for w, _ in sorted(initial)] if (n >= 2 or before[0] == 1) else []
        if revision and 1 in present and case[-1] in ("mid", "sim"):
            changes.append(("-", "V"))
        check(edits == changes, case, trace[:n], edits, changes)
    if after:
        totals.update(revisions=1, removed=edits.count(("-", "V")), retained="H" in shown)


def boundaries(pair):
    starts, blocks = pair
    archive = {}
    waiting = None, None, None

    def reject(bad):
        prior = dict(archive)
        try:
            deliver(archive, 0, bad)
        except ValueError:
            check(archive == prior, "rejected packet changed archive", bad)
        else:
            raise RuntimeError("accepted invalid packet", bad)

    for packet in pair:
        key, time = packet.rows[0]
        for duplicate in (time, time/2):
            reject(packet._replace(rows=packet.rows + ((key, duplicate),), count=packet.count+1))
    check(deliver(archive, 0, starts) == waiting)
    for bad in (blocks._replace(scope=(8, 3)), blocks._replace(scope=(7, 4)),
                blocks._replace(rows=blocks.rows[:-1]), blocks._replace(until=F(1, 2))):
        check(deliver(archive, 0, bad) == waiting, bad)
    # An early block needs the same contact, already started at that time.
    reject(blocks._replace(rows=((("H", 2), starts.until),), count=1))
    reject(blocks._replace(rows=((("H", 1), starts.until/2),), count=1))
    result = deliver(archive, 0, blocks)
    reject(blocks._replace(rows=(), count=0))
    check(deliver(archive, 0, starts) == result and result[:2] == (True, True))

    archive = {}
    deliver(archive, 0, blocks)
    reject(starts._replace(rows=starts.rows[:-1], count=starts.count-1))
    check(deliver(archive, 0, starts) == result)


def main():
    data = dict(motion["cases"]())
    totals, first = Counter(), {}
    for case in data:
        revised = case[-1] in ("sim", "mid", "end")
        for before in ORDERS:
            for after in ORDERS if revised else ((),):
                history(case, data, before, after, totals)
        if revised:
            old = expected(case, (0, 1))[2]
            final = expected(case[:3] + ("none",), (0, 1))[2]
            for rule, wrong in (("remove_all", {}), ("keep_old", old)):
                if wrong != final:
                    totals[rule] += 1
                    first.setdefault(rule, (case, wrong, final))
    check(len(data) == 144 and totals["reads"] == 3168 and totals["unknown"] == 1144
          and totals["revisions"] == 288
          and totals["removed"] == 192 and totals["retained"] == 96
          and totals["remove_all"] == 24 and totals["keep_old"] == 48, totals)
    case = next(k for k in data if k[2:] == (0, "sim"))
    boundaries(publish(data[case], case[0], 0))
    print("motions", len(data), dict(totals))
    for rule, witness in first.items():
        print(rule, "first(case,wrong,expected)", witness)
    print("PASS")


if __name__ == "__main__":
    main()
