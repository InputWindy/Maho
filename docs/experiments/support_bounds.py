"""Three unilateral supports, docs/SUPPORT_BOUNDS_AND_REVOCATION.md §3."""
from collections import Counter
from fractions import Fraction as F
from itertools import combinations, product
from pathlib import Path
from runpy import run_path
from typing import NamedTuple

local = run_path(str(Path(__file__).with_name("local_loads.py")))
check, SCOPE, TIMES = local["check"], local["SCOPE"], local["TIMES"]
X = (-1, 0, 1)
SITES = range(3)


def vertices(gaps, moment):
    """A positive triple can move both ways along (1,-2,1)."""
    if len(gaps) != len(SITES) or any(gap < 0 for gap in gaps):
        raise ValueError("invalid support geometry")
    active = [i for i in SITES if not gaps[i]]
    points = set()
    for i in active:
        if 2 * X[i] == moment:
            points.add(tuple(2 if k == i else 0 for k in SITES))
    for i, j in combinations(active, 2):
        right = F(moment - 2 * X[i], X[j] - X[i])
        if 0 <= right <= 2:
            row = [0, 0, 0]
            row[i], row[j] = 2 - right, right
            points.add(tuple(row))
    return sorted(points)


def bounds(state, center=None):
    points = vertices(*state)
    if not points:
        raise ValueError("no equilibrium")
    if center is not None:
        ordered = sorted(points, key=lambda p: p[1])
        a, b = ordered[0], ordered[-1]
        if not a[1] <= center <= b[1]:
            raise ValueError("inconsistent measurement")
        fraction = F(center - a[1], b[1] - a[1]) if a != b else 0
        points = [tuple(u + fraction * (v-u) for u, v in zip(a, b))]
    return tuple((min(col), max(col)) for col in zip(*points))


def reference(gaps, moment):
    """Use middle force t. Each positive gap fixes one required value of t."""
    lo, hi = 0, 2 - abs(moment)
    for gap, required in zip(gaps, (2-moment, 0, 2+moment)):
        if gap:
            lo, hi = max(lo, required), min(hi, required)
    if lo > hi:
        return ()
    # Each component is affine and nonnegative. Signs are constant in the interior.
    return tuple((F(2-moment-t, 2), t, F(2+moment-t, 2))
                 for t in sorted({lo, F(lo+hi, 2), hi}))


def answer(low, high):
    return "yes" if low else "maybe" if high else "no"


def static_cases():
    limits, samples, counts, first = {}, {}, Counter(), {}
    for gaps, moment in product(product((0, 1), repeat=3), range(-3, 4)):
        state = gaps, moment
        points = vertices(*state)
        ref = reference(*state)
        check(set(points) == set(ref[::2]), state, points, ref)
        for reading in [None] + [F(i, 2) for i in range(-1, 6)]:
            valid = ref and (reading is None or ref[0][1] <= reading <= ref[-1][1])
            try:
                got = bounds(state, reading)
            except ValueError:
                check(not valid, state, reading)
                counts["impossible" if reading is None else "rejected"] += 1
                continue
            check(valid, state, reading, got)
            if reading is not None:
                expected = F(2-moment-reading, 2), reading, F(2+moment-reading, 2)
                check(got == tuple((x, x) for x in expected), state, reading, got)
                counts["measured"] += 1
                continue
            check(got == tuple((min(col), max(col)) for col in zip(*ref)), state, got, ref)
            limits[state] = got
            counts["multiple"] += len(points) > 1
            for i, (lo, hi) in enumerate(got):
                samples[state, i] = sorted(set(row[i] for row in ref))
                fact = answer(lo, hi)
                counts[fact] += 1
                counts["positive_variable"] += 0 < lo < hi
                for rule, guess in (("one", "yes" if points[0][i] else "no"),
                                    ("touch", "no" if gaps[i] else "yes"),
                                    ("blanket", "maybe" if len(points) > 1 else fact)):
                    if guess != fact:
                        counts[rule] += 1
                        first.setdefault(rule, (state, "LMR"[i], guess, fact))
    check(len(limits) == 19 and counts["impossible"] == 37, counts)
    check((counts["multiple"], counts["positive_variable"], counts["measured"],
           counts["rejected"]) == (3, 2, 27, 365), counts)
    check((counts["one"], counts["touch"], counts["blanket"]) == (7, 17, 2), counts)
    check((counts["yes"], counts["no"], counts["maybe"]) == (23, 27, 7), counts)
    # With zero moment either L or M can be unloaded, never both.
    center = ((0, 0, 0), 0)
    ends = vertices(*center)
    check(all(limits[center][i][0] == 0 for i in SITES)
          and min(l+m for l, m, r in ends) == 1
          and all(min(row) == 0 for row in ends)
          and (F(1, 2), 1, F(1, 2)) in reference(*center)
          and bounds(center, 1) == ((F(1, 2),)*2, (1, 1), (F(1, 2),)*2), ends)
    print("states", len(limits), dict(sorted(counts.items())))
    for rule, witness in first.items():
        print(rule, "first(state,site,wrong,expected)", witness)
    return limits, samples


def summarize(spans):
    low, high = zip(*spans)
    relation = set()
    if not low[0] or not low[-1]:
        relation.add("absent")  # at least one endpoint has no load
    if high[0] and high[-1]:
        if high[1]:
            relation.add("same")
        if not low[1]:
            relation.add("split")
    return answer(any(low), any(high)), answer(all(low), all(high)), sorted(relation)


def histories(limits, samples):
    ever, always, categories = Counter(), Counter(), Counter()
    for case in product(limits, repeat=3):
        for i in SITES:
            result = summarize([limits[s][i] for s in case])
            # Independently reconstruct every local witness using round seven.
            some, every, records = set(), set(), set()
            for forces in product(*(samples[s, i] for s in case)):
                rows = tuple((t, case[t][0][i], forces[t]) for t in TIMES)
                data = local["recover"](local["Report"](SCOPE, 1, "LMR"[i], rows))
                some.add(any(p.load for p in data))
                every.add(all(p.load for p in data))
                left, _, right = data
                if not left.load or not right.load:
                    records.add("absent")
                elif left[1:] == right[1:]:
                    records.add("same")
                else:
                    records.add("split")

            def classify(values):
                return "maybe" if len(values) > 1 else "yes" if True in values else "no"

            expected = classify(some), classify(every), sorted(records)
            check(result == expected, case, i, result, expected)
            ever[result[0]] += 1
            always[result[1]] += 1
            categories["+".join(result[2])] += 1
    check(ever == {"yes": 15833, "no": 2355, "maybe": 2389}, ever)
    check(always == {"yes": 1583, "no": 17403, "maybe": 1591}, always)
    check(categories == {"absent": 14763, "same": 1583, "split": 1571,
                         "absent+same": 915, "absent+split": 1069, "same+split": 399,
                         "absent+same+split": 277}, categories)
    print("histories", 19**3, "ever", dict(ever), "always", dict(always))
    print("endpoints", dict(categories))


class Packet(NamedTuple):
    scope: tuple
    revision: int
    rows: tuple  # interval, (three gaps, moment), optional measured middle force


class Reader:
    def __init__(self):
        self.shown = {}
        self.select(0)

    def select(self, revision):
        self.revision = revision
        self.current = self.packet = None

    def deliver(self, packet):
        if packet.scope != SCOPE or packet.revision != self.revision:
            raise ValueError("outside current scope")
        if sorted(t for t, _, _ in packet.rows) != list(TIMES):
            raise ValueError("incomplete or duplicate coverage")
        packet = packet._replace(rows=tuple(sorted(packet.rows)))
        if self.packet:
            if packet != self.packet:
                raise ValueError("conflict")
            return set(), set()
        rows = [bounds(state, reading) for _, state, reading in packet.rows]
        hints = {}
        for i in SITES:
            for t in TIMES:
                if rows[t][i][0] > 0:
                    hints[i, t] = hints[i, "step"] = packet.revision
        add, drop = hints.keys() - self.shown.keys(), self.shown.keys() - hints.keys()
        self.current, self.shown, self.packet = rows, hints, packet
        return add, drop


def revisions():
    # R always carries at both ends. The middle interval has zero moment.
    reader = Reader()

    def reject(packet):
        before = reader.packet, tuple(reader.current or ()), reader.shown.copy()
        try:
            reader.deliver(packet)
        except ValueError:
            check(before == (reader.packet, tuple(reader.current or ()), reader.shown), packet)
        else:
            raise RuntimeError("invalid packet accepted", packet)

    baseline = {(2, 0), (2, 2), (2, "step")}
    stale, stale_display = None, {}
    for v, (measurement, extra, middle) in enumerate((
            (None, set(), "maybe"),
            (0, {(0, 1), (0, "step"), (2, 1)}, "yes"),
            (2, {(1, 1), (1, "step")}, "no"),
            (None, set(), "maybe"))):
        rows = tuple((t, ((0, 0, 0), m), measurement if t == 1 else None)
                     for t, m in enumerate((1, 0, 1)))
        packet = Packet(SCOPE, v, rows)
        reader.select(v)
        check(reader.current is None and reader.shown == stale_display)
        reject(packet._replace(scope=SCOPE[::-1]))
        reject(packet._replace(rows=rows[:2]))
        reject(packet._replace(rows=rows[:2] + rows[:1]))
        reject(packet._replace(rows=rows[:2] + ((2, rows[2][1], 2),)))
        for gaps in ((-1, 0, 0), (0, 0), (0, 0, 0, 0)):
            reject(packet._replace(rows=rows[:2] + ((2, (gaps, 1), None),)))
        if stale:
            reject(stale)
        old, new = set(reader.shown), baseline | extra
        check(reader.deliver(packet) == (new - old, old - new), packet)
        check(reader.shown == dict.fromkeys(new, v)
              and answer(*reader.current[1][2]) == middle, packet)
        check(reader.deliver(packet._replace(rows=rows[::-1])) == (set(), set()))
        reject(packet._replace(rows=rows[:2] + ((2, rows[2][1], 0),)))
        if stale:
            reject(stale)
        print("revision", v, "R middle", middle, "add/drop/rebind", len(new-old), len(old-new), len(old & new))
        stale, stale_display = packet, reader.shown.copy()


if __name__ == "__main__":
    histories(*static_cases())
    revisions()
    print("PASS")
