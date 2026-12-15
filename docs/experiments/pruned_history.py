"""Pruning and authoritative withdrawal, CONTACT_IDENTITY_AND_RECOVERY.md §3."""
from collections import Counter
from itertools import permutations, product
from pathlib import Path
from runpy import run_path
from typing import NamedTuple


prior = run_path(str(Path(__file__).with_name("report_revision.py")))
check, targets = prior["check"], prior["targets"]
A, B, C = (prior[name] for name in "ABC")
CASES = (None, C._replace(calibration="S"), C)
SCOPE = (1, "shared", "stream-1")
KEYS = frozenset("ABCST")


class Row(NamedTuple):
    revision: int
    key: str
    value: object
    scope: tuple = SCOPE


def valid(row):
    if row.scope != SCOPE or row.key not in KEYS:
        return False
    value = row.value
    if row.key in ("S", "T"):
        return isinstance(value, bool)
    if value is None:
        return row.key == "C"  # explicit absence, covered by the stream position
    return (isinstance(value, prior["Report"]) and value.source == row.key
            and value.world == SCOPE[0] and value.shared and value.calibration in ("S", "T"))


def active(state):
    return frozenset(r for key in "ABC" if (r := state[key])
                     and r.observation and state[r.calibration])


class Replica:
    """The stream is immutable. A complete cut covers all keys, including deletions."""

    def __init__(self, pages, publish):
        self.publish = publish
        self.effects = prior["Reader"]()  # only its independent confirm/execute ledger
        self.through = 0
        self.target = pages[0].revision
        self.answers = self.state = None
        check(self.recover(pages, ()), pages)

    def prune(self, summary_only):
        # No delivery log. Keep the current rows only in the detailed case.
        if summary_only:
            self.state = None

    def install(self, state):
        observations = (r.observation for r in active(state))
        answers = prior["infer"](observations, targets)
        self.through, self.state, self.answers = self.target, state, answers
        self.publish(self.through, answers)

    def receive(self, row):
        if not valid(row) or row.revision <= self.target:
            return
        self.target = row.revision
        if self.state is None or self.target != self.through + 1:
            self.answers = self.state = None
        else:
            self.install(self.state | {row.key: row.value})

    def recover(self, pages, suffix):
        if self.through == self.target:  # no outstanding recovery
            return False
        if not pages or len(pages) != len(KEYS) or {p.key for p in pages} != KEYS:
            return False
        cut = pages[0].revision
        if cut < self.through or cut + len(suffix) != self.target:
            return False
        if any(p.revision != cut or not valid(p) for p in pages):
            return False
        staged = {p.key: p.value for p in pages}
        for n, row in enumerate(suffix, cut + 1):
            if row.revision != n or not valid(row):
                return False
            staged[row.key] = row.value
        self.install(staged)
        return True


def stream(c, order):
    return (Row(1, "A", A), Row(2, "B", B), Row(3, "C", c),
            *(Row(n, key, False if key == "S" else None)
              for n, key in enumerate(order, 4)))


def snapshot(log, cut):
    # Authority only. The replica receives fixed pages, never the source log.
    state = {"S": True, "T": True, "C": None}
    for row in log[:cut]:
        state[row.key] = row.value
    return tuple(Row(cut, k, v) for k, v in state.items())


def reference(worlds, c, order, cut):
    removed = order[:cut - 3]
    reports = set() if "S" in removed else {A, B}
    if c and "C" not in removed and ("S" not in removed or c == C):
        reports.add(c)
    return reports, prior["reference"](worlds, (r.observation for r in reports), targets)


def confirm(replica, issued):
    for identity in (42, 41):
        if replica.effects.confirm(identity, "paid"):
            issued.append(identity)
    check(issued == [42, 41] and replica.effects.executed == {42: "paid", 41: "paid"},
          issued, replica.effects.executed)


def histories(worlds):
    totals, wrong, first = Counter(), Counter(), {}
    for c, order, reverse, summary, direct in product(
            CASES, permutations("SC"), (False, True), (False, True), (False, True)):
        log = stream(c, order)
        published, expected, issued = [], [], []
        reader = Replica(snapshot(log, 3), lambda n, answers: published.append((n, answers)))
        confirm(reader, issued)
        reader.prune(summary)
        totals["histories"] += 1

        def inspect(head, target, new=False, pruned=False):
            ready = head == target
            reports, answers = reference(worlds, c, order, head)
            if new:
                expected.append((head, answers))
            check((reader.through, reader.target) == (head, target) and published == expected,
                  log, head, target, published, expected)
            check(reader.answers == (answers if ready else None), log, reader.answers, ready)
            if not ready or pruned:
                check(reader.state is None, head, target)
            else:
                check(active(reader.state) == reports, reader.state, reports)
            totals[answers[2] if ready else "recovering"] += 1

        inspect(3, 3, True, summary)
        current = 5 if reverse else 4
        waiting = reverse or summary
        reader.receive(log[current - 1])
        inspect(3 if waiting else current, current, not waiting)
        reader.receive(log[2])  # late copy while recovering or after incremental update
        inspect(3 if waiting else current, current)
        confirm(reader, issued)
        if waiting:
            base = current if direct else 3
            check(reader.recover(snapshot(log, base), log[base:current]), log, base)
            totals["recoveries"] += 1
            totals["replayed"] += current - base
            inspect(current, current, True)
        if not reverse:
            totals["after4_" + reader.answers[2]] += 1
        reader.receive(log[3 if reverse else 4])
        inspect(5, 5, not reverse)
        for row in log:
            reader.receive(row)
            inspect(5, 5)
        confirm(reader, issued)
        totals["executions"] += len(issued)

        # Count a bad answer once per history at the first target or after old C arrives.
        retained = reference(worlds, c, order, current)[1][2] == "fail"
        controls = {"keep_summary": (True, retained), "clear_all": (False, retained),
                    "restore_old_C": (c == C, False)}
        for name, (bad, good) in controls.items():
            if bad != good:
                wrong[name] += 1
                first.setdefault(name, (c and c.calibration, order, current, bad, good))
    print("traces", dict(totals))
    print("wrong traces", dict(wrong), "first", first)
    check(totals == {"histories": 48, "recoveries": 36, "replayed": 30, "executions": 96,
                     "after4_fail": 16, "after4_unknown": 8,
                     "fail": 72, "unknown": 324, "recovering": 72}, totals)
    check(wrong == {"keep_summary": 32, "clear_all": 16, "restore_old_C": 16}, wrong)


def boundaries(worlds):
    log = stream(C, "SC")
    pages = snapshot(log, 3)
    published, issued = [], []
    reader = Replica(pages, lambda n, answers: published.append((n, answers)))
    confirm(reader, issued)
    reader.prune(True)
    reader.receive(log[3])
    check(reader.answers is None and reader.target == 4, "contiguous but no basis")
    reader.receive(log[4])
    reader.receive(log[3])
    other = (2, "shared", "stream-1")
    bad = {
        "obsolete": (snapshot(log, 2), log[2:]),
        "scope": (tuple(p._replace(scope=other) for p in pages), log[3:]),
        "incomplete": (pages[1:], log[3:]),
        "duplicate": (pages[1:] + pages[1:2], log[3:]),
        "mixed": (pages[:-1] + snapshot(log, 4)[-1:], log[3:]),
        "missing": (pages, log[4:]),
        "hole": (pages, log[4:] * 2),
        "foreign tail": (pages, (log[3], log[4]._replace(scope=other))),
        "superseded": (snapshot(log, 4), ()),
    }
    for name, args in bad.items():
        check(not reader.recover(*args), name)
        check((reader.through, reader.target) == (3, 5) and reader.answers is None
              and reader.state is None and len(published) == 1, name, published)
        confirm(reader, issued)
    check(reader.recover(pages, log[3:]), "complete")
    expected = [(n, reference(worlds, C, "SC", n)[1]) for n in (3, 5)]
    for cut in (4, 5):
        check(not reader.recover(snapshot(log, cut), ()), "unsolicited reply", cut)
        check((reader.through, reader.target) == (5, 5) and published == expected
              and reader.answers == expected[-1][1] and not active(reader.state),
              "partial or repeated publication", cut, published)
        confirm(reader, issued)
    try:
        reader.effects.confirm(41, "changed")
    except ValueError:
        confirm(reader, issued)
    else:
        raise RuntimeError("changed effect accepted")

    # A fresh stream position cannot restore a revoked calibration.
    shared = C._replace(calibration="S")
    copy_log = stream(shared, "SC")[:4] + (Row(5, "C", shared._replace(revision=2)),)
    observed = []
    copy = Replica(snapshot(copy_log, 3), lambda n, answers: observed.append((n, answers)))
    copy.prune(True)
    copy.receive(copy_log[3])
    check(copy.recover(snapshot(copy_log, 4), ()), "revoked S")
    copy.receive(copy_log[4])
    empty = prior["reference"](worlds, (), targets)
    check(observed == [(3, reference(worlds, shared, "SC", 3)[1]), (4, empty), (5, empty)]
          and copy.state["C"] == copy_log[4].value and not active(copy.state),
          "revoked copy", observed, copy.state)

    # Separate branch: a valid recovery may expose contradictory observations.
    revised = log[:3] + (Row(4, "B", prior["replacement"]), log[4])
    replica = Replica(pages, lambda n, answers: published.append((n, answers)))
    replica.prune(True)
    replica.receive(revised[3])
    check(replica.recover(snapshot(revised, 4), ()), "replacement")
    for n, reports, outcome in ((4, (A, prior["replacement"], C), "conflict"),
                                (5, (A, prior["replacement"]), "pass")):
        if n == 5:
            replica.receive(revised[4])
        answers = prior["reference"](worlds, (r.observation for r in reports), targets)
        check(active(replica.state) == set(reports) and answers == replica.answers
              and answers[2] == outcome, n, answers)
    print("target 4 -> 5, rejected", len(bad), "pending + 1 late + 1 duplicate,"
          " changed effect rejected, revoked copy inactive, conflict -> pass")


if __name__ == "__main__":
    matches = prior["execute_worlds"]()
    histories(matches)
    boundaries(matches)
    print("PASS")
