"""A scheduled departure and two checkpoint cuts. See ROUTE_DECISION_REPLAY.md."""
from collections import Counter
from copy import deepcopy
from itertools import product
from pathlib import Path
from runpy import run_path
from typing import NamedTuple

here = Path(__file__).resolve().parent
routes = run_path(str(here / "route_windows.py"))
Map, Plan, Search, reference = (routes[k] for k in ("Map", "Plan", "Search", "reference"))
batch = run_path(str(here / "step_recovery.py"))
World, check, LOG, FEET = (batch[k] for k in ("World", "check", "LOG", "FEET"))
Mark, CounterSink = (batch["platform"][k] for k in ("Mark", "CounterSink"))

MAPS = (Map((2,), 0, 5), Map((3,), 0, 5), Map((2,), 2, 5), Map((2,), None, None))
BUDGETS = ((0, 0, 0, 0), (2, 2, 0, 0), (5, 0, 0, 0),
           (2, 3, 0, 0), (2, 0, 3, 0), (2, 0, 2, 1))
# Goal, lifetime, visible revision. The old ticket had another origin.
SCOPE = ("G", 1, 1)
OLD = (1, Plan(1, 1, "direct"))
CURRENT = 2


class Case(NamedTuple):
    snapshot: Map
    budget: tuple
    earliest: int
    change: tuple
    reverse: bool
    balance: int
    wall: int | None


class Decision(NamedTuple):
    status: str
    intent: Plan | None
    paid: int
    balance: int
    progress: int
    marks: tuple


class Read(NamedTuple):
    work: int
    flight: tuple | None
    received: tuple | None
    scope: tuple
    cancelled: bool
    ignored: tuple
    decision: Decision | None


class Departure:
    def __init__(self, snapshot, balance):
        self.search = Search(snapshot)
        self.balance = balance
        self.scope = SCOPE
        self.cancelled = False
        self.flight = self.received = self.decision = None
        self.writes = 0

    def tick(self, case, step):
        if step == case.change[0]:
            match case.change[1]:
                case "cancel":
                    self.cancelled = True
                case "target":
                    self.scope = ("H", 1, 1)
                case "renew":
                    self.scope = ("G", 2, 1)
                case "map":
                    self.scope = ("G", 1, 2)

        # A dispatched job may still complete after revocation or expiry.
        if self.search.result() == "pending":
            self.search.advance(case.budget[step - 1])
            if self.search.result() != "pending":
                self.flight = (CURRENT, self.search.result())
        callbacks = [OLD] if step >= 3 else []
        if self.flight and step >= case.earliest:
            callbacks.append(self.flight)
            self.flight = None
        elif step == 4 and self.received:
            callbacks.append(self.received)
        ignored = []
        for ticket, result in reversed(callbacks) if case.reverse else callbacks:
            if ticket == CURRENT and self.decision is None:
                self.received = (ticket, result)
            else:
                ignored.append(ticket)

        if step == 3:
            self.depart(case.wall)
        return Read(self.search.work, self.flight, self.received, self.scope,
                    self.cancelled, tuple(sorted(ignored)), self.decision)

    def depart(self, wall):
        self.writes += 1
        intent = None
        if self.cancelled or self.scope != SCOPE:
            status = "revoked"
        elif not self.received:
            status = "expired"
        elif self.received[1] is None:
            status = "unreachable"
        else:
            status, intent = "request", self.received[1]
        paid = int(bool(intent and self.balance))
        self.balance -= paid
        distance = {"fast": 2, "slow": 1, "direct": 3}[intent.route] if paid else 0
        actual = distance if wall is None else min(wall, distance)
        marks = tuple(Mark((CURRENT, x), 3, x) for x in range(1, actual + 1))
        self.decision = Decision(status, intent, paid, self.balance, actual, marks)


def expected(case):
    """Compute each read from input prefixes, without running the preparation queue."""
    finish = next((n for n in range(1, 5) if sum(case.budget[:n]) >= 5), 5)
    due = max(finish, case.earliest)
    answer = reference(case.snapshot)
    message = (2, answer)
    when, event = case.change
    if event:
        status = "revoked"
    elif due > 3:
        status = "expired"
    else:
        status = "unreachable" if answer is None else "request"
    plan = answer if status == "request" else None
    granted = case.balance == 1 and plan is not None
    cells = {"direct": (1, 2, 3), "fast": (1, 2), "slow": (1,)}[plan.route] if granted else ()
    feet = tuple(Mark((2, x), 3, x) for x in cells if case.wall is None or x <= case.wall)
    decision = Decision(status, plan, int(granted), 0 if granted else case.balance, len(feet), feet)
    scopes = {"target": ("H", 1, 1), "renew": ("G", 2, 1), "map": ("G", 1, 2)}
    return tuple(Read(min(sum(case.budget[:n]), 5), message if finish <= n < due else None,
                      message if due <= min(n, 3) else None,
                      scopes.get(event, SCOPE) if when <= n else SCOPE,
                      event == "cancel" and when <= n,
                      ((1,) if n >= 3 else ()) + ((2,) if n == 4 and due <= 4 else ()),
                      decision if n >= 3 else None)
                 for n in range(1, 5))


def suffix(state, case, cut):
    return tuple(state.tick(case, step) for step in range(cut + 1, 5))


def study(case, counts):
    truth = expected(case)
    result = truth[2].decision
    prior = case._replace(budget=BUDGETS[2], earliest=1, change=(0, None), wall=None)
    prediction = suffix(Departure(prior.snapshot, prior.balance), prior, 0)
    check(prediction == expected(prior), "prediction", case)
    old = prediction[2].decision
    counts.update(cases=1, changed_intent=old.intent != result.intent,
                  changed_grant=old.paid != result.paid, changed_marks=old.marks != result.marks,
                  grants=result.paid, marks=len(result.marks), work=truth[-1].work,
                  duplicate=truth[2].received is not None,
                  late=2 in truth[3].ignored and truth[2].received is None)
    counts[result.status] += 1
    if result.status == "expired":
        counts[{0: "starved", 4: "partial", 5: "in_flight"}[truth[2].work]] += 1

    authority = Departure(case.snapshot, case.balance)
    for cut in (1, 2):
        check(authority.tick(case, cut) == truth[cut - 1], "prefix", case, cut)
        restored = deepcopy(authority)
        corrected = truth[:cut] + suffix(restored, case, cut)
        check(corrected == truth and restored.writes == 1, "replay", case, cut)
        counts.update(replayed=4 - cut, checkpoints=1)

        # Remove just one piece of the checkpoint, preserving later inputs.
        for field in ("search", "flight", "received", "cancelled", "scope"):
            if field == "search":
                if authority.search.work not in range(1, 5):
                    continue
            elif field == "scope" and authority.scope == SCOPE:
                continue
            elif not getattr(authority, field):
                continue
            broken = deepcopy(authority)
            if field == "search":
                broken.search = Search(case.snapshot)
            elif field == "scope":
                broken.scope = SCOPE
            elif field == "cancelled":
                broken.cancelled = False
            else:
                setattr(broken, field, None)
            wrong = suffix(broken, case, cut)[-1].decision
            counts[field + "_intent"] += wrong.intent != result.intent
            counts[field + "_grant"] += wrong.paid != result.paid

    check(suffix(authority, case, 2) == truth[2:] and authority.writes == 1
          and authority.balance == result.balance, "authority", case)


class Batch(World):
    """Step 3 is the sole write. The two readers acknowledge its batch independently."""
    def __init__(self, case):
        self.departure = Departure(case.snapshot, case.balance)
        self.journal = self.catalog = self.committed = ()
        self.repair = False
        self.ack = [0, 0]
        self.recorded, self.sink = [], CounterSink()

    def begin(self, case, fault):
        if self.repair or self.committed:
            return "blocked"
        self.rows = self.departure.tick(case, 3).decision
        self.repair = True
        return self.publish(1, fault)

    def consume(self, reader, fault):
        if not self.committed or self.ack[reader]:
            return "blocked"
        if fault == "before":
            return "retry"
        if reader == LOG:
            if not self.recorded:
                self.recorded.append(self.committed[0])
        else:
            self.sink.deliver(self.committed[0].marks)
        if fault == "after":
            return "retry"
        self.ack[reader] = 1
        return "ack"


def deliver(case, faults, order, losses, counts):
    world = Batch(case)
    truth = expected(case)
    decision = truth[2].decision
    ack, applied = [0, 0], [0, 0]
    for step in (1, 2):
        check(world.departure.tick(case, step) == truth[step - 1], "setup", case)

    def observe(journal, committed):
        check(world.departure.writes == 1 and world.rows == decision
              and world.departure.balance == decision.balance, "rewrite", case)
        check(world.journal == (decision,) * journal and world.repair != committed
              and world.catalog == world.committed == (decision,) * committed, "visibility", case)
        check(world.ack == ack and world.recorded == [decision] * applied[LOG], "log", case)
        marks = decision.marks if applied[FEET] else ()
        check(tuple(world.sink.processed.values()) == marks and world.sink.count == len(marks),
              "effects", case)
        counts["reads"] += 1

    for attempt, fault in enumerate((*faults, None)):
        outcome = world.publish(1, fault) if attempt else world.begin(case, fault)
        counts["publications"] += 1
        check(outcome == (fault or "committed"), "publish", case)
        check(world.begin(case, None) == world.publish(2, None) == "blocked", "repeat", case)
        if fault:
            for reader in order:
                check(world.consume(reader, None) == "blocked", "early", case)
        observe(fault != "journal", not fault)
    check(world.publish(1, None) == "blocked", "late repair", case)
    for reader in order:
        fault = losses[reader]
        if fault:
            check(world.consume(reader, fault) == "retry", "retry", case)
            applied[reader] = int(fault == "after")
            counts[fault] += 1
            observe(True, True)
        check(world.consume(reader, None) == "ack", "ack", case)
        ack[reader] = applied[reader] = 1
        check(world.consume(reader, None) == "blocked", "duplicate", case)
        observe(True, True)
    check(world.departure.tick(case, 4) == truth[3], "late", case)
    world.sink.deliver(decision.marks)
    observe(True, True)
    counts.update(batches=1, payments=decision.paid, effects=world.sink.count)


def run():
    counts = Counter()
    changes = ((0, None), *product((2, 3), ("cancel", "target", "renew", "map")))
    for args in product(MAPS, BUDGETS, (1, 3, 4), changes, (False, True), (0, 1), (1, None)):
        study(Case(*args), counts)
    check(counts["cases"] == 5184 and counts["checkpoints"] == 10368
          and counts["replayed"] == 25920 and counts["grants"] == 72
          and counts["late"] == counts["duplicate"] == 1728
          and counts["request"] == 144 and counts["unreachable"] == 48
          and counts["revoked"] == 4608 and counts["expired"] == 384, "cases", counts)
    for key in ("changed", "search", "flight", "received", "cancelled", "scope"):
        check(counts[key + "_intent"] == 2 * counts[key + "_grant"] > 0, key, counts)
    check(min(counts[k] for k in ("starved", "partial", "in_flight", "changed_marks")) > 0,
          "expiry", counts)
    faults = ((), ("catalog",), ("journal", "catalog"))
    for snapshot, wall, sequence, order, losses in product(
            MAPS, (1, None), faults, ((LOG, FEET), (FEET, LOG)), product((None, "before", "after"), repeat=2)):
        case = Case(snapshot, BUDGETS[4], 3, changes[0], False, 1, wall)
        deliver(case, sequence, order, losses, counts)
    check(counts["batches"] == 432 and counts["publications"] == 864
          and counts["payments"] == 324 and counts["effects"] == 486
          and counts["before"] == counts["after"] == 288, "delivery", counts)
    print(" ".join(f"{key}={value}" for key, value in sorted(counts.items())))
    print("PASS")


if __name__ == "__main__":
    run()
