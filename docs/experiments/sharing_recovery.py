"""Shared evidence during recovery. See LOCAL_LOAD_AND_SHARING.md §3."""
from collections import Counter
from itertools import product
from pathlib import Path
from runpy import run_path
from typing import NamedTuple


previous = run_path(str(Path(__file__).with_name("pruned_history.py")))
prior, Row, check = (previous[k] for k in ("prior", "Row", "check"))
A, B, C, passed, goals = (prior[k] for k in ("A", "B", "C", "replacement", "targets"))
personal = C._replace(shared=False, calibration="personal-T")


class Grant(NamedTuple):
    world: int
    reader: int
    group: str
    stream: str
    generation: int


old = Grant(1, 7, "ABC", "measure", 1)
denied = old._replace(group="", generation=2)
limited = old._replace(group="A", generation=2)
renewed = old._replace(generation=3)


class Candidate(NamedTuple):
    grant: Grant
    through: int
    pages: tuple


class Replica:
    """Only trusted control messages change the grant. All data require recovery."""

    def __init__(self, local, publish):
        self.local = local  # immutable personal observation with its own valid calibration
        self.publish = publish
        self.effects = prior["Reader"]()
        self.grant = None
        self.control(old, 2)

    def control(self, grant, target):
        if (grant.world, grant.reader) != (old.world, old.reader):
            return False
        if self.grant and grant.generation <= self.grant.generation:
            return False
        self.grant, self.target = grant, target
        self.through = 0
        self.state = None
        return True

    def accepts(self, row):
        if not self.grant.group or row.scope != self.grant or row.key not in self.keys():
            return False
        if row.key in ("S", "T"):
            return isinstance(row.value, bool)
        r = row.value
        return r is None or (isinstance(r, prior["Report"]) and r.source == row.key
                             and r.shared and r.world == self.grant.world
                             and r.calibration in self.keys() & {"S", "T"})

    def keys(self):
        return frozenset("AS") if self.grant.group == "A" else previous["KEYS"]

    def notice(self, row):
        if self.accepts(row) and row.revision > self.target:
            self.target, self.state = row.revision, None

    def prepare(self, pages, suffix=()):
        if self.through == self.target or len(pages) != len(self.keys()):
            return None
        cut = pages[0].revision
        if cut < self.through or cut + len(suffix) != self.target:
            return None
        if any(row.revision != cut or not self.accepts(row) for row in pages):
            return None
        staged = {row.key: row for row in pages}
        if staged.keys() != self.keys():
            return None
        for n, row in enumerate(suffix, cut + 1):
            if row.revision != n or not self.accepts(row):
                return None
            staged[row.key] = row
        return Candidate(self.grant, self.target, tuple(staged.values()))

    def install(self, candidate):
        if (candidate.grant != self.grant or candidate.through != self.target
                or self.through == self.target):
            return False
        self.state = {row.key: row.value for row in candidate.pages}
        self.through = candidate.through
        self.publish((self.grant, self.through, self.read()))
        return True

    def read(self):
        active = set(self.local)
        if self.state is not None:
            for key in self.grant.group:
                report = self.state[key]
                if report and report.observation and self.state[report.calibration]:
                    active.add(report)
        answers = prior["infer"]((r.observation for r in active), goals)
        return self.through != self.target, active, answers, answers[2] == "fail"


def pages(grant, cut, b=None, c=None):
    state = {"A": A, "S": True}
    if grant.group == "ABC":
        state.update(B=b, C=c, T=True)
    return tuple(Row(cut, key, value, grant) for key, value in state.items())


def cases():
    yield old, 4, None, True
    yield denied, 0, None, True
    for n, direct in product((3, 4), (True, False)):
        yield limited, n, None, direct
        for b in (None, passed):
            yield renewed, n, b, direct


def histories(worlds):
    totals, wrong, first = Counter(), Counter(), {}
    for mode, timing, (grant, target, b, direct) in product(
            ("absent", "shared", "personal"), ("before", "staged", "after"), cases()):
        published, expected, issued = [], [], []
        c = C if mode == "shared" else None
        local = {personal} if mode == "personal" else set()
        reader = Replica(frozenset(local), published.append)
        trace = (mode, timing, grant.group, target, b and b.source, direct)
        totals["histories"] += 1

        def inspect(scope, head, goal, new=False):
            # Enumerate applicable sources directly from authority, not from transmitted pages.
            reports = local.copy()
            if head == goal and scope != denied:
                reports.add(A)
                if scope == old:
                    reports.add(B)
                    if c:
                        reports.add(c)
                elif scope == renewed and b:
                    reports.add(passed)
            answers = prior["reference"](worlds, (r.observation for r in reports), goals)
            wanted = (head < goal, reports, answers, answers[2] == "fail")
            if new:
                expected.append((scope, head, wanted))
            check((reader.grant, reader.through, reader.target) == (scope, head, goal)
                  and (reader.state is None) == (not head or head < goal)
                  and reader.read() == wanted and published == expected,
                  trace, wanted, reader.read(), published, expected)
            totals["reads"] += 1
            totals["recovering" if head < goal else answers[2]] += 1
            return wanted

        def contrast(rule, bad, good):
            if bad != good:
                wrong[rule] += 1
                first.setdefault(rule, (trace, bad, good))

        check(reader.install(reader.prepare(pages(old, 2, B, c))), trace)
        inspect(old, 2, 2, True)
        previous["confirm"](reader, issued)
        # Revision 3 never arrives. Even a complete cut at 2 cannot bridge this gap.
        reader.notice(Row(4, "T", True, old))
        inspect(old, 2, 4)
        reply = pages(old, 4, B, c)
        if timing != "before":
            pending = reader.prepare(reply)
            check(pending is not None, trace)
            inspect(old, 2, 4)
            if timing == "after":
                check(reader.install(pending), trace)
                inspect(old, 4, 4, True)

        if grant in (denied, renewed):
            check(reader.control(denied, 0), trace)
            revoked = inspect(denied, 0, 0)
            contrast("clear_all", False, revoked[3])
            previous["confirm"](reader, issued)
        if grant in (limited, renewed):
            check(reader.control(grant, target), trace)
            inspect(grant, 0, target)
        previous["confirm"](reader, issued)

        if timing == "before":
            pending = reader.prepare(reply)
            check((pending is not None) == (grant == old), trace)
        if timing != "after" and pending is not None:
            accepted = reader.install(pending)
            check(accepted == (grant == old), trace)
            contrast("receipt_only", True, accepted)
        head = 4 if grant == old else 0
        inspect(grant, head, target, grant == old and timing != "after")
        # Same name and revision would admit an old full reply before the new one.
        check(reader.prepare(reply) is None, trace)
        if grant != old:
            contrast("name_revision", (old.group, 4) == (grant.group, target), False)
        inspect(grant, head, target)
        if grant != old:
            reader.notice(Row(5, "A", A, old))
            inspect(grant, head, target)
        check(not reader.control(old, 2), trace)
        inspect(grant, head, target)
        if grant == renewed:
            check(not reader.control(denied, 0), trace)
            inspect(grant, 0, target)

        if grant in (limited, renewed):
            # At 2 the full group has B. At 3 replace or remove B. At 4 reaffirm S.
            change = ("B", b) if grant == renewed else ("A", A)
            suffix = (Row(3, *change, grant), Row(4, "S", True, grant))[:target - 2]
            baseline = pages(grant, 2, B) if not direct else pages(grant, target, b)
            candidate = reader.prepare(baseline, () if direct else suffix)
            check(candidate is not None, trace)
            inspect(grant, 0, target)
            check(reader.install(candidate), trace)
            inspect(grant, target, target, True)
            check(not reader.install(candidate), trace)
            inspect(grant, target, target)
            totals["direct" if direct else "replay"] += 1
            totals["suffix_rows"] += 0 if direct else len(suffix)
        previous["confirm"](reader, issued)
        totals["executions"] += len(issued)
        totals["publications"] += len(expected)

    print("traces", dict(totals))
    print("wrong traces", dict(wrong), "first", first)
    check(totals == {"histories": 126, "reads": 1458, "recovering": 930, "fail": 282,
                     "unknown": 174, "pass": 48, "conflict": 24, "executions": 252,
                     "publications": 282, "direct": 54, "replay": 54, "suffix_rows": 81}, totals)
    check(wrong == {"name_revision": 36, "receipt_only": 39, "clear_all": 27}, wrong)


def boundaries(worlds):
    published, issued = [], []
    reader = Replica((), published.append)
    previous["confirm"](reader, issued)
    for other in (limited._replace(world=2), limited._replace(reader=8)):
        check(not reader.control(other, 3), other)
    check(reader.control(limited, 3), limited)
    full = pages(limited, 3)
    forbidden = Row(3, "B", B, limited)
    reader.notice(forbidden._replace(revision=5))
    check(reader.target == 3 and not reader.prepare(full + (forbidden,))
          and not reader.prepare(pages(limited, 2), (forbidden,)), limited)

    check(reader.control(renewed, 3), renewed)
    approved = reader.prepare(pages(renewed, 3, passed))
    check(approved is not None, renewed)
    reader.notice(Row(4, "S", True, renewed))
    check(not reader.install(approved), "superseded candidate")
    base = pages(renewed, 2, B)
    tail = (Row(3, "B", passed, renewed), Row(4, "S", True, renewed))
    invalid = {
        "old page": (pages(old, 2, B)[:1] + base[1:], tail),
        "old suffix": (base, (tail[0]._replace(scope=old), tail[1])),
        "gap": (base, tail[1:] * 2),
        "mixed": (base[:1] + pages(renewed, 3, passed)[1:], tail),
        "short": (base, tail[:1]),
        "missing": (base[1:], tail),
        "duplicate": (base[1:] + base[-1:], tail),
    }
    for field, value in (("world", 2), ("reader", 8), ("stream", "other"), ("group", "A")):
        other = renewed._replace(**{field: value})
        invalid[field] = (tuple(row._replace(scope=other) for row in base), tail)
        reader.notice(Row(5, "A", A, other))
    for name, args in invalid.items():
        check(reader.prepare(*args) is None and not published and reader.state is None
              and (reader.grant, reader.through, reader.target) == (renewed, 0, 4), name)

    check(reader.install(reader.prepare(base, tail)), "full recovery")
    answers = prior["reference"](worlds, (A.observation, passed.observation), goals)
    expected = (False, {A, passed}, answers, False)
    check(published == [(renewed, 4, expected)] and reader.read() == expected,
          "single publication", published)
    try:
        reader.effects.confirm(41, "changed")
    except ValueError:
        previous["confirm"](reader, issued)
    else:
        raise RuntimeError("changed effect accepted")
    print("rejected excluded B, superseded candidate,", len(invalid), "invalid replies and changed effect")


if __name__ == "__main__":
    matches = prior["execute_worlds"]()
    histories(matches)
    boundaries(matches)
    print("PASS")
