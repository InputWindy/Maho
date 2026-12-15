"""Three world steps, two readers and publication repair. See JOINT_HISTORY_AND_RETRY.md."""
from collections import Counter
from itertools import product
from pathlib import Path
from runpy import run_path

platform = run_path(str(Path(__file__).with_name("platform_replay.py")))
Trial, Frame, Motion, Client = (platform[name] for name in ("Trial", "Frame", "Motion", "Client"))
advance, simulate, reference = (platform[name] for name in ("advance", "simulate", "reference"))
check = platform["check"]
LOG, FEET = 0, 1


class World:
    """One pending batch. Journal and catalog are internal until outer confirmation."""
    def __init__(self, case):
        self.case = case
        rest = Motion(0, 0, 0, False, False, False)
        self.rows = Frame((0, 1), (), ((None, "initial", 3),), 0, (rest, rest), (case.start,) * 2, ())
        self.writes = []
        self.journal = self.catalog = self.committed = ()
        self.repair = False
        self.ack = [0, 0]
        self.recorded = []
        self.client = Client(simulate(case, case.guess))

    def begin(self, step, fault):
        if self.repair or min(self.ack) != len(self.committed) or step != len(self.committed) + 1:
            return "blocked"
        delta = (1, self.case.truth, -1)[step - 1]
        self.rows = advance(self.case, step, self.rows, self.rows.platform + delta)
        self.writes.append(step)
        self.repair = True
        return self.publish(step, fault)

    def publish(self, step, fault):
        if not self.repair or step != len(self.committed) + 1:
            return "blocked"
        if fault == "journal":
            return "journal"
        self.journal = self.committed + (self.rows,)
        if fault == "catalog":
            return "catalog"
        self.catalog = self.journal
        self.committed = self.catalog
        self.repair = False
        return "committed"

    def consume(self, reader, step, fault):
        if step != len(self.committed) or self.ack[reader] >= step:
            return "blocked"
        if fault == "before":
            return "retry"
        if reader == LOG:
            batch = self.committed[-1].decisions
            if len(self.recorded) < step:
                self.recorded.append(batch)
            else:
                check(self.recorded[step - 1] == batch, "log conflict", step)
        else:
            # At prefix one the unknown second displacement remains a prediction.
            # At prefix two only the prescribed final displacement (-1) remains.
            base = self.committed[-1].platform
            samples = {}
            for index in range(step + 1, 4):
                base += self.case.guess if index == 2 else -1
                samples[index] = base
            result = self.client.correct(self.case, self.committed, samples)
            check(result in ("accepted", "old"), "correction", step, result)
        if fault == "after":
            return "retry"
        self.ack[reader] = step
        return "ack"


def visible(predicted, corrected):
    # Expected display allocation follows first appearance, independently of revision code.
    original = {mark.key: n for n, mark in enumerate(predicted, 1)}
    serial = len(original)
    view = {}
    for mark in corrected:
        if mark.key not in original:
            serial += 1
            original[mark.key] = serial
        view[mark.key] = (original[mark.key], mark)
    return serial, view


def study(case, faults, order, losses, totals):
    truth = reference(case, case.truth)
    guess = reference(case, case.guess)
    predicted = tuple(m for f in guess for m in f.marks)
    actual = tuple(m for f in truth for m in f.marks)
    views = (visible(predicted, predicted), visible(predicted, actual))
    expected_log = [f.decisions for f in truth]
    world = World(case)
    client = world.client
    ack, applied = [0, 0], [0, 0]
    context = (case, faults, order, losses)

    def observe(written, journal, committed):
        totals["reads"] += 1
        check(world.writes == list(range(1, written + 1)) and world.rows == truth[written - 1],
              "authority", context, written)
        check(world.repair == (written != committed) and world.journal == truth[:journal]
              and world.catalog == world.committed == truth[:committed], "publication", context)
        check(world.ack == ack and world.recorded == expected_log[:applied[LOG]],
              "reader progress", context, ack, applied)
        cursor = applied[FEET]
        check(client.cursor == cursor and client.work == (0, 2, 3, 3)[cursor]
              and client.frames == (truth if cursor >= 2 else guess), "replay", context, cursor)
        check((client.view.serial, client.view.visible) == views[cursor >= 2], "display", context)
        expected = tuple(m for m in actual if m.step <= cursor)
        check(client.sink.count == len(expected) and tuple(client.sink.processed.values()) == expected,
              "effects", context, cursor)

    for step in (1, 2, 3):
        sequence = faults if step == 2 else ()
        for attempt, fault in enumerate((*sequence, None)):
            result = (world.publish if attempt else world.begin)(step, fault)
            totals["publications"] += 1
            if not fault:
                check(result == "committed", context, result)
                break
            check(result == fault, context, result)
            journal = step if fault == "catalog" else step - 1
            observe(step, journal, step - 1)
            check(world.begin(step, None) == world.publish(step + 1, None) == "blocked", context)
            for reader in order:
                check(world.consume(reader, step, None) == "blocked", "early", context)
            observe(step, journal, step - 1)
            totals[fault] += 1

        check(world.publish(step, None) == "blocked", "late repair", context)
        observe(step, step, step)
        for reader in order:
            for wrong in (step - 1, step + 1):
                check(world.consume(reader, wrong, None) == "blocked", "wrong batch", context, wrong)
            fault = losses[reader] if step == 2 else None
            if fault:
                check(world.consume(reader, step, fault) == "retry", context, reader)
                if fault == "after":
                    applied[reader] = step
                    if reader == FEET:
                        totals["lost_with_marks" if truth[step - 1].marks else "lost_empty"] += 1
                totals[fault] += 1
                observe(step, step, step)
            check(world.begin(step + 1, None) == "blocked", "backpressure", context)
            check(world.consume(reader, step, None) == "ack", "retry lost", context)
            ack[reader] = applied[reader] = step
            check(world.consume(reader, step, None) == "blocked", "duplicate", context)
            observe(step, step, step)
        check(world.begin(step, None) == "blocked", "duplicate input", context)
        # Deliver confirmed effects again independently of the world's reader checks.
        client.sink.deliver(tuple(mark for frame in world.committed for mark in frame.marks))
        observe(step, step, step)

    totals["cases"] += 1
    totals["writes"] += len(world.writes)
    totals["replay"] += client.work
    totals["recorded"] += sum(map(len, world.recorded))
    totals["executed"] += client.sink.count
    totals["empty_steps"] += sum(not f.marks for f in truth)
    before = {m.key: m for m in predicted}
    totals["retimed"] += any(m.key in before and m.step != before[m.key].step for m in actual)


def run():
    totals = Counter()
    faults = ((), ("catalog",), ("journal", "catalog"))
    loss = (None, "before", "after")
    policies = tuple(product(faults, ((LOG, FEET), (FEET, LOG)), product(loss, repeat=2)))
    for bits, wall, start, due, direction in product(product("01", repeat=3), (5, 4, None),
                                                      (0, 3, 15), (4, 3, 2), (-1, 1)):
        priority = "".join(bits)
        completion = "".join("1" if bit == "0" else "0" for bit in bits)
        case = Trial(priority, completion, wall, start, due, direction, -direction, (1, 2, 3))
        for policy in policies:
            study(case, *policy, totals)
    n = 8 * 3**3 * 2 * 3 * 2 * 3**2
    check(totals["cases"] == n and totals["writes"] == totals["replay"] == 3 * n
          and totals["recorded"] == 6 * n and totals["publications"] == 4 * n, "work", totals)
    check(totals["journal"] == n // 3 and totals["catalog"] == totals["before"] == totals["after"]
          == 2 * n // 3 and totals["lost_with_marks"] + totals["lost_empty"] == n // 3
          and min(totals["lost_with_marks"], totals["lost_empty"], totals["retimed"]) > 0,
          "coverage", totals)
    print(" ".join(f"{key}={value}" for key, value in sorted(totals.items())))
    print("PASS")


if __name__ == "__main__":
    run()
