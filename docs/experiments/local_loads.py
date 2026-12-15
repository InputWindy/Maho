"""Two local supports of one body, docs/LOCAL_LOAD_AND_SHARING.md §3."""
from collections import Counter
from copy import deepcopy
from fractions import Fraction
from itertools import product
from pathlib import Path
from runpy import run_path
from typing import NamedTuple

check = run_path(str(Path(__file__).with_name("contact_episodes.py")))["check"]
SCOPE = (7, 3, 11, 19)  # actor lifetime, attempt, body and floor shape lifetimes
ORDERS = ("LR", "RL")
TIMES = range(3)
# Action line, gaps at x = -1 and +1. Each interval is an equilibrium on its own.
STATES = {"A": (-1, 0, 0), "B": (0, 0, 0), "C": (1, 0, 0),
          "D": (-1, 0, 1), "E": (1, 1, 0)}


class Report(NamedTuple):
    scope: tuple
    revision: int
    side: str
    rows: tuple  # one (interval, gap, force) per interval, including explicit zeros


class Sample(NamedTuple):
    force: int
    contact: int  # 0 means separated
    load: int  # numbered within contact, 0 means unloaded


def publish(case, revision):
    rows = {"L": [], "R": []}
    for t, state in enumerate(case):
        x, gl, gr = STATES[state]
        right = Fraction(2 * (x + 1), 2)  # moment about the left support
        left = 2 - right
        check(min(left, right) >= 0 and left * gl == right * gr == 0, state)
        rows["L"].append((t, gl, left))
        rows["R"].append((t, gr, right))
    return {s: Report(SCOPE, revision, s, tuple(values)) for s, values in rows.items()}


def recover(packet):
    if sorted(t for t, _, _ in packet.rows) != list(TIMES):
        raise ValueError("missing or duplicate interval")
    samples = []
    contact = load = 0
    for _, gap, force in sorted(packet.rows):
        if gap < 0 or not 0 <= force <= 2 or gap * force:
            raise ValueError("impossible local support")
        if not gap and (not samples or not samples[-1].contact):
            contact += 1
            load = 0
        if force and (not samples or not samples[-1].load):
            load += 1
        samples.append(Sample(force, 0 if gap else contact, load if force else 0))
    return tuple(samples)


def reference(case, side, revision):
    """From fixture labels. None = open gap. Count boundaries in each prefix."""
    values = {"L": (2, 1, 0, 2, None), "R": (0, 1, 2, None, 2)}[side]
    forces = [values["ABCDE".index(c)] for c in case]
    starts = [i for i in TIMES if forces[i] is not None and (not i or forces[i-1] is None)]
    loads = [i for i in TIMES if forces[i] and (not i or not forces[i-1])]
    samples, shown = [], {}
    for t, force in enumerate(forces):
        contacts = [i for i in starts if i <= t]
        c = len(contacts) if force is not None else 0
        n = sum(contacts[-1] <= i <= t for i in loads) if force else 0
        samples.append(Sample(force or 0, c, n))
        if force:
            shown[t] = {(revision, c, n)}
    if shown:
        shown["step"] = set.union(*shown.values())
    return tuple(samples), shown


class Reader:
    def __init__(self):
        self.shown = {"L": {}, "R": {}}
        self.select(0)

    def select(self, revision):
        # Trusted notice. Retain only the presentation, never the decision input.
        self.revision = revision
        self.current = {}

    def deliver(self, packet):
        side = packet.side
        if packet.scope != SCOPE or packet.revision != self.revision or side not in self.shown:
            raise ValueError("outside selected attempt, revision or shape pair")
        samples = recover(packet)
        if side in self.current:
            if self.current[side] != samples:
                raise ValueError("conflicting report")
            return {}
        old = self.shown[side]
        new = {}
        for t, row in enumerate(samples):
            if row.load:
                reason = (packet.revision, row.contact, row.load)
                new[t] = {reason}
                new.setdefault("step", set()).add(reason)
        self.current[side] = samples
        self.shown[side] = new
        return {k: (old.get(k), new.get(k)) for k in old.keys() | new.keys()}


def history(cases, packets, oracle, before, after, counts):
    reader = Reader()
    wanted = {}
    display = {"L": {}, "R": {}}

    def observe(changes, expected):
        check(reader.current == wanted and reader.shown == display and changes == expected,
              cases, before, after, reader.current, wanted, reader.shown, display, changes, expected)
        counts.update(reads=1, unknown_sides=2-len(wanted))

    for version, order in enumerate((before, after)):
        if version:
            reader.select(version)
            wanted.clear()
            observe({}, {})
        for side in order:
            packet = packets[version][side]
            samples, hints = oracle[version][side]
            wanted[side] = samples
            edits = {}
            for key in (*TIMES, "step"):
                prior, now = display[side].get(key), hints.get(key)
                if prior != now:
                    edits[key] = (prior, now)
                    if version:
                        unit = "step" if key == "step" else "slot"
                        event = "add" if not prior else "remove" if not now else "rebind"
                        counts[unit + "_" + event] += 1
            display[side] = hints
            observe(reader.deliver(packet), edits)
            if version:
                for stale in packets[0].values():
                    try:
                        reader.deliver(stale)
                    except ValueError:
                        observe({}, {})
                    else:
                        raise RuntimeError("accepted obsolete report", stale)
                observe(reader.deliver(packet), {})


def boundaries():
    packet = publish("ACA", 0)["L"]
    reader = Reader()
    reader.deliver(publish("ACA", 0)["R"])

    def reject(bad):
        prior = deepcopy((reader.current, reader.shown))
        try:
            reader.deliver(bad)
        except ValueError:
            check(prior == (reader.current, reader.shown), bad)
        else:
            raise RuntimeError("accepted invalid packet", bad)

    for i in range(len(SCOPE)):
        reject(packet._replace(scope=SCOPE[:i] + (0,) + SCOPE[i+1:]))
    reject(packet._replace(side="other"))
    reject(packet._replace(revision=1))
    reject(packet._replace(rows=packet.rows[:2]))
    reject(packet._replace(rows=packet.rows[:2] + packet.rows[:1]))
    for gap, force in ((1, 1), (-1, 0), (0, -1), (0, 3)):
        reject(packet._replace(rows=packet.rows[:2] + ((2, gap, force),)))
    reader.deliver(packet._replace(rows=packet.rows[::-1]))
    reject(publish("ACE", 0)["L"])
    check(not reader.deliver(packet) and reader.current["L"] == reference("ACA", "L", 0)[0])


def main():
    counts, first = Counter(), {}
    cases = ["".join(cs) for cs in product(STATES, repeat=3)]
    packets = {(case, v): publish(case, v) for case in cases for v in range(2)}
    oracle = {(case, v): {s: reference(case, s, v) for s in "LR"}
              for case in cases for v in range(2)}

    def compare(rule, case, key, guess, truth):
        if guess != truth:
            counts[rule] += 1
            first.setdefault(rule, (case, key, guess, truth))

    contacts, loads = Counter(), Counter()
    for case in cases:
        for side in "LR":
            samples = recover(packets[case, 0][side])
            check(samples == oracle[case, 0][side][0], case, side, samples)
            for t, row in enumerate(samples):
                if row.contact and (not t or not samples[t-1].contact):
                    contacts[t] += 1
                if row.load and (not t or not samples[t-1].load):
                    loads[t] += 1
                since_first = any(x.contact == row.contact and x.load for x in samples[:t+1])
                for rule, guess in (("whole", True), ("touch", bool(row.contact)),
                                    ("since_first", since_first)):
                    compare(rule, case, (side, t), guess, bool(row.load))

        for t, state in enumerate(case):
            for replacement in STATES:
                if state == replacement:
                    continue
                new = case[:t] + replacement + case[t+1:]
                pair = case, new
                reports = packets[case, 0], packets[new, 1]
                expected = oracle[case, 0], oracle[new, 1]
                counts["pairs"] += 1
                for before, after in product(ORDERS, repeat=2):
                    history(pair, reports, expected, before, after, counts)
                for side in "LR":
                    prior, now = [data[side][1] for data in expected]
                    if all(0 in table and 2 in table for table in (prior, now)):
                        counts["split"] += 1 in prior and 1 not in now
                        counts["merge"] += 1 not in prior and 1 in now
                    previous, revised = [data[side][0] for data in expected]
                    for a, b in zip(previous, revised):
                        if a.load and b.load and (a.contact, a.load) != (b.contact, b.load):
                            counts["renumbered"] += 1
                for unit, keys in (("slot", TIMES), ("step", ("step",))):
                    old, final = [tuple((s, k) for s in "LR" for k in keys if k in data[s][1])
                                  for data in expected]
                    compare("clear_" + unit, pair, unit, (), final)
                    compare("keep_" + unit, pair, unit, old, final)

    boundaries()
    check([contacts[i] for i in TIMES] == [200, 40, 40], contacts)
    check([loads[i] for i in TIMES] == [150, 60, 60], loads)
    check(len(cases) == 125 and counts["pairs"] == 1500 and counts["reads"] == 66000
          and counts["unknown_sides"] == 42000, counts)
    check((counts["whole"], counts["touch"], counts["since_first"]) == (300, 150, 66)
          and counts["clear_slot"] == counts["clear_step"] == 1500
          and (counts["keep_slot"], counts["keep_step"]) == (1200, 288), counts)
    check(counts["split"] == counts["merge"] == 108 and counts["renumbered"] == 420, counts)
    print("cases", len(cases), "contacts", contacts.total(), "loads", loads.total())
    print(dict(sorted(counts.items())))
    for rule, witness in first.items():
        print(rule, "first(case,key,wrong,expected)", witness)
    print("PASS")


if __name__ == "__main__":
    main()
