"""Delayed control and personal observations. SUPPORT_BOUNDS_AND_REVOCATION.md §3."""
from collections import Counter
from itertools import product
from pathlib import Path
from runpy import run_path
from typing import NamedTuple


base = run_path(str(Path(__file__).with_name("sharing_recovery.py")))
prior, Row, check, goals = (base[k] for k in ("prior", "Row", "check", "goals"))
old, denied, limited, renewed = (base[k] for k in ("old", "denied", "limited", "renewed"))
A, B, passed, pages = (base[k] for k in ("A", "B", "passed", "pages"))
C = base["C"]._replace(shared=False)  # personal raw record; interpretation needs old T
D = base["personal"]._replace(source="D")  # independent calibration
confirm = base["previous"]["confirm"]


class Calibration(NamedTuple):
    grant: tuple
    through: int
    version: int | None


class View(NamedTuple):
    grant: tuple
    through: int
    target: int
    reports: frozenset
    answers: tuple
    proofs: tuple  # minimal reasons for a detour in this finite vocabulary


class Observer(base["Replica"]):
    def __init__(self, independent, publish):
        self.raw = C
        self.sample = old, 1
        self.calibration = None
        super().__init__((D,) if independent else (), publish)

    def install(self, candidate, stamp):
        # Trusted metadata accompanies one complete cut. Version is scoped to the grant.
        if ((stamp.grant, stamp.through) != (candidate.grant, candidate.through)
                or (stamp.grant, stamp.through) != (self.grant, self.target)
                or self.through == self.target):
            return False
        self.calibration = stamp.grant, stamp.version
        return super().install(candidate)

    def read(self):
        _, active, _, _ = super().read()
        if (self.state is not None and self.sample == self.calibration
                and self.state[self.raw.calibration]):
            active.add(self.raw)
        answers = prior["infer"]((r.observation for r in active), goals)
        proofs = []
        if answers[2] == "fail":
            # Preserve the cited measurement(s) and the grant of the calibration.
            for reason, dependency in (((self.raw,), self.sample), ((D,), None),
                                  ((A, B), self.grant)):
                if set(reason) <= active:
                    proofs.append((reason, dependency))
        return View(self.grant, self.through, self.target, frozenset(active), answers, tuple(proofs))


def decide(request, authority):
    # Serialized at the authority, including the current conflict check.
    return request in authority.proofs


def propose(view):
    return next(iter(view.proofs), None)


def change(reader, event, b):
    if event == "keep":
        return
    if event in ("deny", "renew", "restore", "reverse"):
        check(reader.control(denied, 0), event)
        if event == "deny":
            return
        check(reader.control(renewed, 2), event)
        new_b = {"renew": None, "restore": B, "reverse": passed}[event]
        return reader.prepare(pages(renewed, 2, new_b)), Calibration(renewed, 2, 1)
    if event == "limit":
        check(reader.control(limited, 2), event)
        return reader.prepare(pages(limited, 2)), Calibration(limited, 2, None)
    update = Row(3, "T", False, old) if event == "withdraw" else Row(3, "B", passed, old)
    reader.notice(update)
    return reader.prepare(pages(old, 2, b), (update,)), Calibration(old, 3, 1)


def expected(worlds, independent, joint, event, elapsed):
    # Directly from the initial conditions and delivered prefix, without Replica.
    if elapsed < 0:
        event = "keep"
    grant = {"deny": denied, "limit": limited, "renew": renewed,
             "restore": renewed, "reverse": renewed}.get(event, old)
    target = 0 if event == "deny" else 3 if event in ("withdraw", "conflict") else 2
    through = target
    if elapsed == 0 and event != "keep":
        through = 2 if target == 3 else 0
    ready = through == target and grant != denied
    mixed = ready and event in ("keep", "conflict")
    pair = ready and (event == "restore" or (joint and event in ("keep", "withdraw")))
    wide = ready and event in ("reverse", "conflict")
    reports = frozenset(r for r, present in ((A, ready), (B, pair), (passed, wide),
                                            (C, mixed), (D, independent)) if present)
    answers = prior["reference"](worlds, (r.observation for r in reports), goals)
    # A successful wide walk contradicts every personal proof of insufficient space.
    reasons = () if wide else tuple(reason for reason, present in (
        (((C,), (old, 1)), mixed), (((D,), None), independent), (((A, B), grant), pair)) if present)
    check(bool(reasons) == (answers[2] == "fail"), event, elapsed, answers)
    return View(grant, through, target, reports, answers, reasons)


def histories(worlds):
    totals, wrong, first, unseen = Counter(), Counter(), {}, {}
    events = ("keep", "deny", "limit", "renew", "restore", "reverse", "withdraw", "conflict")
    for independent, joint, event, arrival in product((False, True), (False, True), events, (1, 3, None)):
        trace = independent, joint, event, arrival
        totals["histories"] += 1
        issued, publications, wanted = [], [], []
        b = B if joint else None
        local = Observer(independent, publications.append)
        server = Observer(independent, lambda _: None)
        for reader in (local, server):
            check(reader.install(reader.prepare(pages(old, 2, b)), Calibration(old, 2, 1)), trace)
        original = propose(local.read())
        check(original == ((C,), (old, 1)), trace)
        pending = None
        for t in range(5):
            if t == 1:
                update = change(server, event, b)
                if update:
                    check(server.install(*update), trace)
            if t == arrival:
                pending = change(local, event, b)
            elif pending:
                check(local.install(*pending) and not local.install(*pending), trace)
                pending = None
                totals["recoveries"] += 1
            elapsed = t - arrival if arrival is not None else -1
            here = expected(worlds, independent, joint, event, elapsed)
            there = expected(worlds, independent, joint, event, 1 if t else -1)
            visible, current = local.read(), server.read()
            if t == 0 or (elapsed == 1 and event not in ("deny", "keep")):
                wanted.append((here.grant, here.through, here))
            check(visible == here and current == there and publications == wanted
                  and local.raw == server.raw == C, trace, t, visible, current)
            confirm(local, issued)
            # Each probe is an alternative request at this instant, never a repeated payment.
            fresh = propose(visible)
            old_ok = decide(original, current)
            fresh_ok = decide(fresh, current)
            possible = decide(propose(current), current)
            cited = here.proofs[0] if here.proofs else None
            check((fresh, old_ok, fresh_ok, possible) ==
                  (cited, t == 0 or event == "keep", cited in there.proofs, there.answers[2] == "fail"),
                  trace, t, fresh, current)
            totals["ticks"] += 1
            totals["waiting"] += here.through < here.target
            totals["old_ok"] += old_ok
            totals["proposed"] += fresh is not None
            totals["fresh_ok"] += fresh_ok
            totals["possible"] += possible
            totals["conflict"] += there.answers[2] == "conflict"
            if elapsed < 0 or event == "keep":
                # No control or feedback yet. Group by identical local input prefix.
                key = independent, joint, t
                view = visible, fresh
                check(unseen.setdefault(key, view) == view, trace, t)
                totals["unseen_rejection"] += not old_ok
            comparisons = {
                "personal_owner": (local.raw is not None, C in there.reports),
                "wait_for_notice": (original in here.proofs, old_ok),
                "same_answer": (there.answers[2] == "fail", old_ok),
                "clear_on_denial": (False, event == "deny" and t > 0 and possible),
            }
            for name, (bad, good) in comparisons.items():
                if bad != good:
                    wrong[name] += 1
                    first.setdefault(name, (trace, t, bad, good))
        try:
            local.effects.confirm(41, "changed")
        except ValueError:
            confirm(local, issued)
        else:
            raise RuntimeError("changed effect accepted")
        totals["executions"] += len(issued)
    check(totals == {"histories": 96, "ticks": 480, "waiting": 48, "recoveries": 48,
                     "old_ok": 144, "proposed": 392, "fresh_ok": 216, "possible": 300,
                     "conflict": 72, "unseen_rejection": 168, "executions": 192}, totals)
    check(wrong == {"personal_owner": 288, "wait_for_notice": 168,
                    "same_answer": 156, "clear_on_denial": 24}, wrong)
    print("totals", dict(totals))
    print("wrong ticks", dict(wrong), "first", first)


def replacement(worlds):
    for version in (1, 2):
        server, local = (Observer(False, lambda _: None) for _ in range(2))
        for reader in server, local:
            check(reader.install(reader.prepare(pages(old, 2)), Calibration(old, 2, 1)), "initial")
        original = propose(local.read())
        update = Row(3, "T", True, old)
        stamp = Calibration(old, 3, version)
        for reader in server, local:
            reader.notice(update)
            candidate = reader.prepare(pages(old, 2), (update,))
            check(not reader.install(candidate, Calibration(old, 2, 1))
                  and not reader.install(candidate, Calibration(renewed, 3, 1))
                  and reader.read().reports == set() and not reader.read().proofs, "recovering")
            check(reader.install(candidate, stamp), version)
            active = {A, C} if version == 1 else {A}
            answers = prior["reference"](worlds, (r.observation for r in active), goals)
            view = reader.read()
            check(reader.raw == C and reader.state["T"] and view.reports == active
                  and view.answers == answers and decide(original, view) == (version == 1), version)
            if reader is server:
                check(local.read().reports == {A, C} and propose(local.read()) == original, "delayed")
        check(server.read() == local.read(), version)
    print("same grant, T active: retained version accepted, replacement rejected")


def boundaries():
    published = []
    reader = Observer(False, published.append)
    reader.notice(Row(3, "T", True, old))
    staged = reader.prepare(pages(old, 3))
    reader.notice(Row(4, "T", False, old))

    def unchanged(candidate, stamp):
        before = reader.read(), reader.calibration, reader.state, tuple(published)
        check(candidate and not reader.install(candidate, stamp)
              and before == (reader.read(), reader.calibration, reader.state, tuple(published)),
              "rejected install changed state", candidate, stamp)

    pending = reader.prepare(pages(old, 3), (Row(4, "T", False, old),))
    unchanged(staged, Calibration(old, 3, 1))
    unchanged(staged, Calibration(old, 4, 1))
    unchanged(pending, Calibration(old, 3, 1))
    check(reader.control(denied, 0) and reader.control(renewed, 4), "renew")
    fresh = reader.prepare(pages(renewed, 4))
    unchanged(pending, Calibration(old, 4, 1))
    unchanged(pending, Calibration(renewed, 4, 1))
    unchanged(fresh, Calibration(old, 4, 1))
    check(not reader.control(old, 4), "old grant")
    mixed = tuple(row._replace(scope=old) if row.key == "T" else row for row in pages(renewed, 4))
    check(not reader.prepare(mixed) and not published, "old calibration page")
    reader.notice(Row(5, "T", True, old))
    check(reader.target == 4 and reader.install(fresh, Calibration(renewed, 4, 1)), "new baseline")
    check(reader.raw == C and reader.state["T"] and reader.read().reports == {A}
          and not reader.read().proofs and len(published) == 1, "new T reinterpreted old raw sample")
    # A report pair copied unchanged to a new grant can prove the same proposition.
    # Its former authorization cannot be presented as the current one.
    pair = Observer(False, lambda _: None)
    check(pair.control(renewed, 2), "new grant")
    check(pair.install(pair.prepare(pages(renewed, 2, B)), Calibration(renewed, 2, 1)), "pair")
    view = pair.read()
    check(not decide(((A, B), old), view) and decide(((A, B), renewed), view)
          and not decide(((C,), (renewed, 1)), view), "rewritten grant")
    print("checked staged reply, goal change, mixed T, same-number renewal and late notice")


if __name__ == "__main__":
    worlds = prior["execute_worlds"]()
    histories(worlds)
    replacement(worlds)
    boundaries()
    print("PASS")
