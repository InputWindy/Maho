"""One dash, two settlement policies and independent readers. See CONTACT_REPLAY_SCOPE.md."""
from collections import Counter
from fractions import Fraction
from itertools import product
from pathlib import Path
from runpy import run_path
from typing import NamedTuple

here = Path(__file__).resolve().parent
contact = run_path(str(here / "contact_replay.py"))
solve, reference, predict = (contact[k] for k in ("solve", "reference", "predict"))
batch = run_path(str(here / "step_recovery.py"))
World, visible, check, LOG, FEET = (batch[k] for k in ("World", "visible", "check", "LOG", "FEET"))
View, CounterSink = (batch["platform"][k] for k in ("View", "CounterSink"))


class Foot(NamedTuple):
    key: tuple  # dash number, crossing number
    time: Fraction


class Outcome(NamedTuple):
    paid: int
    report: bool | None  # delivered shortening, or no observation yet
    intent: str
    eligible: bool
    marks: tuple


def choose(report):
    return "detour" if report is True else "straight"


def finish(progress, h, charge_attempt, timely):
    shortened = progress < 2 * h
    paid = int(charge_attempt or not shortened)
    delivered = shortened if timely else None
    marks = tuple(Foot((1, i), Fraction(i, 2)) for i in range(1, int(progress) + 1))
    return Outcome(paid, delivered, choose(delivered), 1 - paid >= 1, marks)


def expected(run, h, charge_attempt, timely):
    # Test each potential crossing against the first impulse, inclusive at contact.
    hits = tuple(e for e in run.events if e[1] == 0)
    marks = tuple(Foot((1, i), Fraction(i, 2)) for i in range(1, 2 * h + 1)
                  if not hits or 2 * hits[0][0] >= i)
    partial = len(marks) != 2 * h
    refund = partial and not charge_attempt
    return Outcome(0 if refund else 1, partial if timely else None,
                   "detour" if timely and partial else "straight", refund, marks)


class Dash(World):
    """Reuse World.publish on a single batch. Only begin may run the authority."""
    def __init__(self, shape, old, speeds, policy):
        self.shape, self.speeds, self.policy = shape, speeds, policy
        self.journal = self.catalog = self.committed = ()
        self.repair = False
        self.ack = [0, 0]
        self.writes, self.ledger, self.recorded = [], [], []
        self.balance, self.held = 1, 0
        self.view, self.sink = View(), CounterSink()
        self.prediction = predict(*shape, *old)
        self.plan = finish(self.prediction[-1], shape[2], *policy)
        self.view.revise(self.plan.marks)
        self.corrections = self.stops = 0

    def begin(self, fault):
        if self.repair or self.committed:
            return "blocked"
        self.balance -= 1
        self.held += 1
        self.ledger.append(("hold", self.balance, self.held))
        motion = solve(*self.shape, *self.speeds)
        self.writes.append(motion.events)
        outcome = finish(motion.progress, self.shape[2], *self.policy)
        self.balance += self.held - outcome.paid
        self.held = 0
        self.ledger.append(("charge" if outcome.paid else "release", self.balance, self.held))
        self.rows = motion, outcome
        self.repair = True
        return self.publish(1, fault)

    def correct(self, *samples):
        reading = predict(*self.shape, *samples)
        if reading is None:
            self.stops += 1
            return False
        self.prediction = reading
        self.plan = finish(reading[-1], self.shape[2], *self.policy)
        self.view.revise(self.plan.marks)
        self.corrections += 1
        return True

    def consume(self, reader, fault, samples=()):
        if not self.committed or self.ack[reader]:
            return "blocked"
        if fault == "before":
            return "retry"
        if reader == LOG:
            if not self.recorded:
                self.recorded.append(self.committed[0])
        elif not self.corrections:
            # Correct the input prefix first. A missing dependency cannot confirm effects.
            if not self.correct(*samples):
                return "missing"
            self.sink.deliver(self.committed[0][1].marks)
        if fault == "after":
            return "retry"
        self.ack[reader] = 1
        return "ack"

    def next_request(self):
        if min(self.ack) != 1:
            return None
        outcome = self.committed[0][1]
        return outcome.intent, self.balance >= 1


def study(inputs, policy, faults, order, losses, counts):
    shape, old, new = inputs
    guess, truth = (reference(*shape, *s) for s in (old, new))
    plans = tuple(expected(run, shape[2], *policy) for run in (guess, truth))
    prior, current = plans
    complete = ((truth, current),)
    views = tuple(visible(prior.marks, plan.marks) for plan in plans)
    missing = len({contact["actor"](reference(*shape, new[0], w)) for w in (-2, 0, 2)}) > 1
    world = Dash(shape, old, new, policy)
    ack, applied = [0, 0], [0, 0]
    stops = 0
    context = (inputs, policy, faults, order, losses)

    def observe(journal, published):
        counts["reads"] += 1
        check(world.writes == [truth.events] and world.rows == complete[0], "motion", context)
        balance = int(current.eligible)
        settlement = ("release" if balance else "charge", balance, 0)
        check(world.ledger == [("hold", 0, 1), settlement]
              and (world.balance, world.held) == (balance, 0), "reservation", context)
        check(world.repair != published and world.journal == complete[:journal]
              and world.committed == world.catalog == complete[:published], "publish", context)
        check(ack == world.ack and tuple(world.recorded) == complete[:applied[LOG]], "log", context)
        cursor = applied[FEET]
        check(world.stops == stops and world.corrections == cursor
              and world.prediction == contact["actor"](truth if cursor else guess)
              and world.plan == plans[cursor], "prediction", context)
        check((world.view.serial, world.view.visible) == views[cursor], "view", context)
        marks = current.marks if cursor else ()
        check(world.sink.count == len(marks) and tuple(world.sink.processed.values()) == marks,
              "effects", context)
        request = (current.intent, current.eligible) if all(ack) else None
        check(world.next_request() == request, "next", context)

    for index, fault in enumerate((*faults, None)):
        result = world.publish(1, fault) if index else world.begin(fault)
        counts["publications"] += 1
        check(result == (fault or "committed"), "status", context)
        observe(fault != "journal", not fault)
        check(world.begin(None) == world.publish(2, None) == "blocked", "rewrite", context)
        if fault:
            for reader in order:
                check(world.consume(reader, None, new) == "blocked", "early read", context)
            observe(fault != "journal", False)

    check(world.publish(1, None) == "blocked", "redundant repair", context)
    for reader in order:
        fault = losses[reader]
        if fault == "before":
            check(world.consume(reader, fault, new[:1]) == "retry", "before", context)
            observe(True, True)
            fault = None
        result = world.consume(reader, fault, new[:1])
        if reader == FEET and missing:
            check(result == "missing", "premature", context)
            stops += 1
            observe(True, True)
            result = world.consume(reader, fault, new)
        applied[reader] = 1
        if fault == "after":
            check(result == "retry", "after", context)
            observe(True, True)
            result = world.consume(reader, None, new)
        check(result == "ack", "missing ack", context)
        ack[reader] = 1
        check(world.consume(reader, None, new) == "blocked", "duplicate", context)
        observe(True, True)
    world.sink.deliver(current.marks)
    observe(True, True)
    counts.update(cases=1, writes=len(world.writes), impacts=len(world.writes[0]),
                  impulse=sum(e[2] for e in world.writes[0]), stops=stops,
                  effects=world.sink.count, empty=not current.marks, paid=current.paid,
                  rerouted=current.intent != prior.intent, changed_fee=current.paid != prior.paid,
                  eligible=current.eligible, detour=current.intent == "detour",
                  late_short=not policy[1] and truth.progress < 2 * shape[2],
                  added=len(current.marks) > len(prior.marks), removed=len(current.marks) < len(prior.marks),
                  before=losses.count("before"), after=losses.count("after"))


def run():
    # (B distance, C gap, horizon), guessed velocities, corrected velocities
    samples = (
        ((2, 1, 1), (2, 2), (0, -2)),
        ((2, 1, 1), (0, -2), (2, 2)),
        ((2, 1, 1), (0, -2), (0, 2)),
        ((1, 3, 1), (2, 2), (-2, 0)),
        ((9, 5, 2), (0, 0), (2, 2)),
        ((6, 1, 2), (2, 2), (0, -2)),
        ((1, 2, 2), (0, 2), (0, -2)),
        ((4, 9, 2), (-2, 2), (0, -2)),
    )
    counts = Counter()
    publications = ((), ("catalog",), ("journal", "catalog"))
    orders = ((LOG, FEET), (FEET, LOG))
    for args in product(samples, product((False, True), repeat=2), publications, orders,
                        product((None, "before", "after"), repeat=2)):
        study(*args, counts)
    n = len(samples) * 4 * 3 * 2 * 9
    check(counts["cases"] == counts["writes"] == n and counts["publications"] == 2 * n
          and counts["before"] == counts["after"] == 2 * n // 3
          and 0 < counts["stops"] < n and counts["paid"] + counts["eligible"] == n
          and counts["late_short"] == counts["detour"] == counts["eligible"] > 0
          and min(counts[k] for k in ("rerouted", "changed_fee", "empty", "added", "removed")) > 0,
          "coverage", counts)
    print(" ".join(f"{key}={value}" for key, value in sorted(counts.items())))
    print("PASS")


if __name__ == "__main__":
    run()
