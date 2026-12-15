"""Finite evidence joins and corrections for docs/ARC_CONTACT_AND_REVISION.md."""
from collections import Counter, defaultdict
from itertools import permutations, product
from pathlib import Path
from runpy import run_path
from typing import NamedTuple


scope = run_path(str(Path(__file__).with_name("contact_scope.py")))
queries = scope["ATTEMPTS"]
check = scope["check"]
states = frozenset(product(range(3), (False, True), (False, True)))
NARROW, WIDE, SPACE = (0, 1, 1, True), (0, 1, 2, True), (0, 1, 2, False)
targets = (NARROW, WIDE, SPACE)


def execute_worlds():
    # One bit per world. Each reference bit comes from an actual traversal.
    matches = defaultdict(int)
    for index, world in enumerate(product(sorted(states), repeat=3)):
        for q in queries:
            matches[q + (scope["travel"](world, q),)] |= 1 << index
    check(index + 1 == 1728 and len(matches) == 128, index, len(matches))
    return matches


def reference(matches, reports, goals):
    possible = (1 << 1728) - 1
    for report in reports:
        possible &= matches[report]
    if not possible:
        return ("conflict",) * len(goals)

    def verdict(q):
        passed = possible & matches[q + (abs(q[1] - q[0]),)]
        return "pass" if passed == possible else "unknown" if passed else "fail"

    return tuple(map(verdict, goals))


def edges(q):
    start, end, size, walk = q
    right = start < end
    passes = frozenset((width, r, l) for width, r, l in states
                       if width >= size and (not walk or (r if right else l)))
    path = range(start, end) if right else range(start - 1, end - 1, -1)
    return tuple((edge, passes) for edge in path)


routes = {q: edges(q) for q in queries}


def infer(reports, goals):
    allowed = [states] * 3
    for report in reports:
        done = report[-1]
        for step, (edge, passes) in enumerate(routes[report[:4]]):
            if step == done:
                allowed[edge] -= passes
                break
            allowed[edge] &= passes
    if not all(allowed):
        return ("conflict",) * len(goals)

    def verdict(q):
        answer = "pass"
        for edge, passes in routes[q]:
            if allowed[edge].isdisjoint(passes):
                return "fail"
            if not allowed[edge] <= passes:
                answer = "unknown"
        return answer

    return tuple(map(verdict, goals))


def pairs(matches):
    reports = sorted(matches)
    singles = {r: tuple(scope["infer"](r, q) for q in queries) for r in reports}
    totals, learned, first = Counter(), Counter(), {}
    conflicts = 0
    for left, right in product(reports, repeat=2):
        pair = (left, right)
        results = infer(pair, queries)
        expected = reference(matches, pair, queries)
        check(results == expected, pair, results, expected)
        if left == right:
            check(results == singles[left], pair)
        if "conflict" in results:
            conflicts += 1
            continue
        totals.update(results)
        for q, a, b, outcome in zip(queries, singles[left], singles[right], results):
            if a == b == "unknown" and outcome != "unknown":
                learned[outcome] += 1
                first.setdefault(outcome, (left, right, q))
    check(sum(totals.values()) == (128**2 - conflicts) * 48 and set(first) == {"pass", "fail"},
          totals, learned)
    check(conflicts == 3024 and totals == {"pass": 112138, "fail": 171408, "unknown": 357734}
          and learned == {"pass": 5920, "fail": 4124}, conflicts, totals, learned)
    print("pairs", 128**2, "conflicts", conflicts, "compatible answers", dict(totals))
    for outcome in sorted(first):
        print("unknown + unknown ->", outcome, learned[outcome], "first", first[outcome])


class Report(NamedTuple):
    source: str
    revision: int
    observation: tuple | None
    calibration: str
    world: int = 1
    shared: bool = True


A = Report("A", 1, NARROW + (1,), "S")
B = Report("B", 1, WIDE + (0,), "S")
C = Report("C", 1, SPACE + (0,), "T")
replacement = B._replace(revision=2, observation=WIDE + (1,))
withdrawal = B._replace(revision=2, observation=None)


class Reader:
    """One trusted revision stream, two known calibrations, no reinstatement."""
    def __init__(self):
        self.seen = {}
        self.latest = {}
        self.revoked = set()
        self.visible = False
        self.changes = []
        self.executed = {}

    def accept(self, event):
        if event == "-S":
            self.revoked.add("S")
        else:
            if not event.shared or event.world != 1 or event.calibration not in ("S", "T"):
                raise ValueError("ineligible")
            identity = event.source, event.revision
            if self.seen.setdefault(identity, event) != event:
                raise ValueError("conflicting payload")
            previous = self.latest.get(event.source)
            if not previous or event.revision > previous.revision:
                self.latest[event.source] = event

        active = frozenset(r for r in self.latest.values()
                           if r.observation and r.calibration not in self.revoked)
        answers = infer((r.observation for r in active), targets)
        display = answers[2] == "fail"
        if display != self.visible:
            self.visible = display
            self.changes.append("show" if display else "hide")
        return active, answers

    def confirm(self, occurrence, payload):
        if occurrence in self.executed:
            if self.executed[occurrence] != payload:
                raise ValueError("conflicting effect")
            return False
        self.executed[occurrence] = payload
        return True


def rebuild(prefix, c, matches):
    # Declarative membership by delivery history, independent of the reader's updates.
    active = set()
    if "-S" not in prefix:
        if "A" in prefix:
            active.add(A)
        if "+B" in prefix:
            active.add(replacement)
        elif "B" in prefix and "-B" not in prefix:
            active.add(B)
    if "C" in prefix and (c == C or "-S" not in prefix):
        active.add(c)
    return active, reference(matches, (r.observation for r in active), targets)


def histories(matches):
    finals, edits, errors = Counter(), Counter(), Counter()
    first = {}
    steps = shown = hidden = executed = 0
    for mode, c in (("absent", None), ("shared", C._replace(calibration="S")), ("independent", C)):
        events = {"A": A, "B": B, "C": c, "-B": withdrawal, "+B": replacement, "-S": "-S"}
        for correction in ("-B", "-S", "+B"):
            for order in permutations(("A", "B", correction) + (("C",) if c else ())):
                reader = Reader()
                trace = order + ("B", correction)
                expected_changes = []
                missed = set()
                was_visible = False
                prior = None
                last = {}
                for n, token in enumerate(trace, 1):
                    steps += 1
                    prefix = trace[:n]
                    active, expected = rebuild(prefix, c, matches)
                    should_show = expected[2] == "fail"
                    if should_show != was_visible:
                        expected_changes.append("show" if should_show else "hide")
                    actual, answers = reader.accept(events[token])
                    check(actual == active and answers == expected and reader.visible == should_show
                          and reader.changes == expected_changes, mode, prefix, actual, active,
                          answers, expected, reader.changes, expected_changes)
                    if n > len(order):
                        check((actual, answers) == prior, mode, prefix, "retransmission")
                    prior = actual, answers

                    # A past execution is confirmed at step two, repeated at the end.
                    if n in (2, len(trace)):
                        issue = reader.confirm(41, "paid")
                        check(issue == (n == 2), mode, prefix)
                        executed += issue
                    check(reader.executed == ({} if n < 2 else {41: "paid"}), mode, prefix)

                    # Four deliberately weaker rules. Count once per trace and rule.
                    if token != "-S":
                        last[events[token].source] = events[token]
                    wrong = {}
                    if mode == "shared" and "-S" in prefix and "C" in prefix:
                        wrong["independent_copy"] = rebuild(prefix, C, matches)[1][2] == "fail"
                    if token in ("-B", "-S") and n <= len(order) and was_visible:
                        wrong["hide_on_retraction"] = False
                    wrong["never_hide"] = "show" in expected_changes
                    overwritten = [r.observation for r in last.values()
                                   if r.observation and not ("-S" in prefix and r.calibration == "S")]
                    wrong["last_arrival"] = infer(overwritten, targets)[2] == "fail"
                    for rule, prediction in wrong.items():
                        if prediction != should_show and rule not in missed:
                            errors[rule] += 1
                            missed.add(rule)
                            first.setdefault(rule, (mode, prefix, prediction, should_show))
                    was_visible = should_show
                finals[answers[2]] += 1
                edits[correction, answers[2]] += 1
                shown += reader.changes.count("show")
                hidden += reader.changes.count("hide")
    check(steps == 954 and finals == {"pass": 6, "fail": 72, "unknown": 36, "conflict": 48},
          steps, finals)
    check((shown, hidden, executed) == (126, 54, 162), shown, hidden, executed)
    check(errors == {"independent_copy": 24, "hide_on_retraction": 36,
                     "never_hide": 54, "last_arrival": 66}, errors)
    print("histories", sum(finals.values()), "prefixes", steps, "final space", dict(edits))
    print("show", shown, "hide", hidden, "executed", executed)
    for rule in sorted(first):
        print(rule, "wrong traces", errors[rule], "first", first[rule])


def boundaries(matches):
    # Narrow succeeds, wide fails. If permits differ, a wide corridor is possible.
    check((matches[A.observation] & matches[B.observation]).bit_count() == 288, "shared permit")
    check(infer((A.observation, B.observation), targets) == ("pass", "fail", "fail"), "A+B")
    split = {width >= 2 for width, narrow, wide in product(range(3), (False, True), (False, True))
             if width >= 1 and narrow and not (width >= 2 and wide)}
    check(split == {False, True}, split)

    reader = Reader()
    reader.accept(A)
    baseline = reader.accept(B)
    for invalid in (replacement._replace(revision=1), replacement._replace(calibration=""),
                    replacement._replace(world=2), replacement._replace(shared=False)):
        try:
            reader.accept(invalid)
        except ValueError:
            check(reader.accept(B) == baseline and reader.changes == ["show"], invalid)
        else:
            raise RuntimeError(invalid)
    reader.accept(C)
    check(reader.accept(replacement)[1] == ("conflict",) * 3, "inconsistent")
    check(reader.accept(C._replace(revision=2, observation=None))[1] == ("pass",) * 3,
          "conflict cleared")
    try:
        reader.accept(replacement._replace(revision=1))
    except ValueError:
        check(reader.accept(B)[1] == ("pass",) * 3, "old revision conflict")
    else:
        raise RuntimeError("changed old report")
    check(reader.confirm(41, "paid") and reader.confirm(42, "paid"), "distinct executions")
    try:
        reader.confirm(41, "changed")
    except ValueError:
        check(reader.executed == {41: "paid", 42: "paid"}, reader.executed)
    else:
        raise RuntimeError("changed execution")
    print("A+B worlds 288, split permits unknown, 5 invalid reports, conflict recovery, effects checked")


if __name__ == "__main__":
    worlds = execute_worlds()
    boundaries(worlds)
    pairs(worlds)
    histories(worlds)
    print("PASS")
