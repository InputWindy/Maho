"""Root-to-gait handoff in one action lifetime. See ROOT_GAIT_REPLAY.md."""
from collections import Counter
from itertools import product
from pathlib import Path
from runpy import run_path
from typing import NamedTuple

batch = run_path(str(Path(__file__).with_name("step_recovery.py")))
World, check, visible, LOG, FEET = (batch[k] for k in ("World", "check", "visible", "LOG", "FEET"))
View, CounterSink = (batch["platform"][k] for k in ("View", "CounterSink"))


class Case(NamedTuple):
    start: int
    first: int | None
    second: int | None
    due: int
    revoke: bool
    offset: int
    speed: int
    third: int | None = None


class Span(NamedTuple):
    source: str
    ticks: int
    x0: int
    x1: int
    a: float
    b: float


class Mark(NamedTuple):
    key: tuple
    step: int
    source: str


class Frame(NamedTuple):
    flight: tuple | None
    received: bool | None
    request: bool
    grant: bool
    spans: tuple[Span, ...]
    marks: tuple[Mark, ...]


def align(root):
    cycle, phase = divmod(root, 4)
    # R -> L occupies three gait ticks, L -> R the other five.
    return 8 * cycle + (phase * 3 / 2 if phase < 2 else 3 + (phase - 2) * 5 / 2)


def points(source, step, a, b):
    left, period = (2, 4) if source == "root" else (3, 8)
    return tuple(Mark((cycle, foot), step, source)
                 for cycle in range(int(a) // period, int(b) // period + 1)
                 for phase, foot in ((left, "L"), (period, "R"))
                 if a < cycle * period + phase <= b)


def advance(case, step, previous):
    x, clock, source = 0, case.start, "root"
    flight = received = None
    if previous:
        last = previous.spans[-1]
        x, clock, source = last.x1, last.b, last.source
        flight = previous.flight
        if flight and flight[0] == step:
            received, flight = flight[1], None
    request = step == 2 and received is True
    grant = request and not case.revoke
    roots = (4, case.offset if grant else 4, 0)[step - 1]
    room = (case.first, case.second, case.third)[step - 1]
    spans = []
    if roots:
        wanted = 2 * roots
        moved = wanted if room is None else min(wanted, room)
        spans.append(Span("root", roots, x, x + moved, clock, clock + roots))
        x += moved
        clock += roots
        if room is not None:
            room -= moved
        if step == 1:
            flight = (case.due, moved < wanted)
    if roots < 4:
        a = align(clock) if source == "root" else clock
        wanted = case.speed * (4 - roots)
        moved = wanted if room is None else min(wanted, room)
        spans.append(Span("gait", 4 - roots, x, x + moved, a, a + moved / 2))
    marks = tuple(m for s in spans for m in points(s.source, step, s.a, s.b))
    return Frame(flight, received, request, grant, tuple(spans), marks)


def simulate(case, prefix=()):
    frames = list(prefix)
    for step in range(len(prefix) + 1, 4):
        frames.append(advance(case, step, frames[-1] if frames else None))
    return tuple(frames)


def reference(case):
    """From scratch, count individual cells and half ticks. No window helpers."""
    x, root, half = 0, case.start, None
    result = []
    switch = 8
    blocked = False
    for step, space in enumerate((case.first, case.second, case.third), 1):
        wall = None if space is None else x + space
        request = blocked and case.due == 2 and step == 2
        if request and not case.revoke:
            switch = 4 + case.offset
        marks, spans = [], []
        for tick in range(4 * (step - 1), 4 * step):
            if tick == switch:
                half = (root // 4) * 16 + (0, 3, 6, 11)[root % 4]
            is_root = tick < switch
            source = "root" if is_root else "gait"
            if not spans or spans[-1].source != source:
                start, x0, a = tick, x, root if is_root else half / 2
            else:
                spans.pop()
            for _ in range(2 if is_root else case.speed):
                if x == wall:
                    if step == 1:
                        blocked = True
                    break
                x += 1
                if not is_root:
                    half += 1
                    if half % 16 in (6, 0):
                        key = ((half - 1) // 16, "L" if half % 16 else "R")
                        marks.append(Mark(key, step, "gait"))
            if is_root:
                root += 1
                if root % 2 == 0:
                    key = ((root - 1) // 4, "L" if root % 4 else "R")
                    marks.append(Mark(key, step, "root"))
            spans.append(Span(source, tick + 1 - start, x0, x, a, root if is_root else half / 2))
        result.append(Frame((case.due, blocked) if step < case.due else None,
                            blocked if step == case.due else None, request, step == 2 and switch < 8,
                            tuple(spans), tuple(marks)))
    return tuple(result)


def events(frames):
    return tuple(mark for frame in frames for mark in frame.marks)


def contrasts(case, truth, totals):
    first, second, third = truth
    lost = simulate(case, (first._replace(flight=None),))
    totals.update(lost_requests=lost[1].request != second.request,
                  lost_grants=lost[1].grant != second.grant, lost_marks=events(lost) != events(truth))
    last = second.spans[-1]
    if last.b % 1:
        broken = second._replace(spans=second.spans[:-1] + (last._replace(b=int(last.b)),))
        short = case._replace(third=1)
        limited = advance(short, 3, second)
        check(limited == reference(short)[2], "short continuation", case)
        wrong = advance(short, 3, broken)
        check(not wrong.marks, "rounded short continuation", case)
        totals.update(residuals=1, residual_marks=advance(case, 3, broken).marks != third.marks,
                      short_moves=limited.spans[0].x1 > last.x1, missed=len(limited.marks))

    spans = [s for frame in truth for s in frame.spans]
    roots = [s for s in spans if s.source == "root"]
    gait = [s for s in spans if s.source == "gait"]
    tick, phase = roots[-1].b, gait[0].a
    expected = tuple(m for m in events(truth) if m.source == "gait")
    # Repeat the point at entry, even when the gait segment makes no progress.
    entry = 4 - len(gait)
    extra = points("gait", entry, phase - 0.5, phase)
    totals.update(duplicates=len(extra))
    if extra:
        check(extra[0].key == next(m.key for m in reversed(events(truth)) if m.source == "root"),
              "boundary", case)
    # Carry all denied root cells once, through the first gait sweep.
    debt = sum(2 * s.ticks - (s.x1 - s.x0) for s in roots)
    gain = debt
    if entry == 2 and case.second is not None:
        gain = min(debt, first.spans[-1].x1 + case.second - gait[0].x1)
    totals.update(clipped=debt > 0, extra_motion=gain > 0)
    for name, clock, extra_cells in (("ratio", 2 * tick, 0), ("floor", int(phase), 0),
                                     ("debt", phase, gain)):
        wrong = ()
        for step, span in enumerate(gait, entry):
            end = clock + (span.x1 - span.x0 + extra_cells) / 2
            wrong += points("gait", step, clock, end)
            clock, extra_cells = end, 0
        totals[name + "_clock"] += clock != gait[-1].b
        totals[name + "_marks"] += wrong != expected


def study(case, totals):
    truth = reference(case)
    history = simulate(case)
    check(history == truth, "windows", case, history, truth)
    prior = case._replace(first=None)
    prediction = simulate(prior)
    check(prediction == reference(prior), "prediction", case)
    old, actual = events(prediction), events(truth)
    second = truth[1]
    totals.update(cases=1, requests=second.request, grants=second.grant,
                  split=len(second.spans) == 2, marks=len(actual), revised=old != actual,
                  shifted=prediction[-1].spans[-1].x1 != truth[-1].spans[-1].x1)
    for cut in (1, 2):
        view, sink = View(), CounterSink()
        view.revise(old)
        # Future inputs are unchanged. No corrected step-one wall is available here.
        restored = simulate(prior, history[:cut])
        replayed = tuple(i for i, (a, b) in enumerate(zip(history, restored), 1) if a is not b)
        check(restored == truth and replayed == ((2, 3) if cut == 1 else (3,)), "replay", case, cut)
        view.revise(events(restored))
        check((view.serial, view.visible) == visible(old, actual), "reconcile", case, cut)
        sink.deliver(events(restored[:cut]))
        check(tuple(sink.processed.values()) == events(truth[:cut]), "confirmation", case, cut)
        totals.update(checkpoints=1, replayed=len(replayed))
    contrasts(case, truth, totals)


class Handoff(World):
    """Enter with one acknowledged root step. Repair publication of step two."""
    def __init__(self, case):
        self.case = case
        self.rows = advance(case, 1, None)
        self.journal = self.catalog = self.committed = (self.rows,)
        self.repair = False
        self.writes = []
        self.ack = [1, 1]
        self.recorded = [self.rows]
        self.sink = CounterSink()
        self.sink.deliver(self.rows.marks)

    def begin(self, step, fault):
        if self.repair or min(self.ack) != len(self.committed) or step != len(self.committed) + 1:
            return "blocked"
        self.rows = advance(self.case, step, self.rows)
        self.writes.append(step)
        self.repair = True
        return self.publish(step, fault)

    def consume(self, reader, step, fault):
        if step != len(self.committed) or self.ack[reader] >= step:
            return "blocked"
        if fault == "before":
            return "retry"
        if reader == LOG:
            if len(self.recorded) < step:
                self.recorded.append(self.committed[-1])
        else:
            self.sink.deliver(self.committed[-1].marks)
        if fault == "after":
            return "retry"
        self.ack[reader] = step
        return "ack"


def deliver(case, faults, order, losses, totals):
    world = Handoff(case)
    truth = reference(case)
    ack, applied = [1, 1], [1, 1]

    def observe(journal, committed):
        check(world.writes == [2] and world.rows == truth[1], "rewrite", case)
        check(world.journal == truth[:journal] and world.catalog == world.committed == truth[:committed]
              and world.repair == (committed == 1), "visibility", case)
        check(world.ack == ack and world.recorded == list(truth[:applied[LOG]]), "log", case)
        expected = events(truth[:applied[FEET]])
        check(tuple(world.sink.processed.values()) == expected and world.sink.count == len(expected),
              "effects", case)
        totals["reads"] += 1

    for attempt, fault in enumerate((*faults, None)):
        outcome = (world.publish if attempt else world.begin)(2, fault)
        totals["publications"] += 1
        check(outcome == (fault or "committed"), "publish", case)
        check(world.begin(2, None) == world.publish(3, None) == "blocked", "duplicate", case)
        if fault:
            for reader in order:
                check(world.consume(reader, 2, None) == "blocked", "early", case)
        observe(1 if fault == "journal" else 2, 1 if fault else 2)
    check(world.publish(2, None) == "blocked", "late repair", case)
    for reader in order:
        check(world.consume(reader, 3, None) == "blocked", "future", case)
        fault = losses[reader]
        if fault:
            check(world.consume(reader, 2, fault) == "retry", "retry", case)
            if fault == "after":
                applied[reader] = 2
            totals[fault] += 1
            observe(2, 2)
        check(world.begin(3, None) == "blocked", "backpressure", case)
        check(world.consume(reader, 2, None) == "ack", "ack", case)
        ack[reader] = applied[reader] = 2
        check(world.consume(reader, 2, None) == "blocked", "redelivery", case)
        observe(2, 2)
    world.sink.deliver(events(world.committed))
    observe(2, 2)
    check(world.begin(3, None) == "committed" and world.committed == truth, "continuation", case)
    totals.update(batches=1, effects=len(truth[1].marks),
                  both=len({m.source for m in truth[1].marks}) == 2)


def run():
    totals = Counter()
    for args in product(range(4), (1, 8, None), (0, 1, None), (2, 3), (False, True),
                        range(4), (0, 1, 3, 5)):
        study(Case(*args), totals)
    check(totals["cases"] == 2304 and totals["checkpoints"] == 4608 and totals["replayed"] == 6912
          and totals["requests"] == 384 and totals["grants"] == 192 and totals["split"] == 144,
          "coverage", totals)
    check(totals["lost_requests"] == totals["requests"] and totals["lost_grants"] == totals["grants"]
          and totals["lost_marks"] == totals["revised"] == 176 and totals["shifted"] == 768,
          "correction", totals)
    check(totals["residuals"] == 96 and totals["residual_marks"] == 0
          and totals["short_moves"] == 72 and totals["missed"] == 9, "residuals", totals)
    check(totals["duplicates"] == totals["floor_clock"] == 1152 and totals["floor_marks"] == 9
          and totals["ratio_clock"] == 1728 and totals["ratio_marks"] == 431, "alignment", totals)
    check(totals["clipped"] == 1792 and totals["extra_motion"] == totals["debt_clock"] == 1668
          and totals["debt_marks"] == 1356, "motion", totals)
    faults = ((), ("catalog",), ("journal", "catalog"))
    for start, offset, sequence, order, losses in product(
            range(4), range(4), faults, ((LOG, FEET), (FEET, LOG)), product((None, "before", "after"), repeat=2)):
        deliver(Case(start, 1, None, 2, False, offset, 5), sequence, order, losses, totals)
    check(totals["batches"] == 864 and totals["publications"] == 1728
          and totals["before"] == totals["after"] == 576 and totals["both"] == 432
          and totals["reads"] == 5472 and totals["effects"] == 1782, "delivery", totals)
    print(" ".join(f"{k}={v}" for k, v in sorted(totals.items())))
    print("PASS")


if __name__ == "__main__":
    run()
