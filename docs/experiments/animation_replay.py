"""Finite replay study. Run from the repository root with Python 3.10+."""

from itertools import product
from typing import NamedTuple


class Occurrence(NamedTuple):
    lifetime: int
    action: int
    cycle: int
    foot: str


class Event(NamedTuple):
    key: Occurrence
    step: int
    surface: str


class Prefix(NamedTuple):
    step: int
    clock: int
    events: tuple[Event, ...]


def check(ok, *context):
    if not ok:
        raise RuntimeError(context)


def intervals(clock, distances, first_step=1):
    """Enumerate intervals. A seam ends its preceding cycle."""
    events = []
    for step, distance in enumerate(distances, first_step):
        end = clock + distance
        for cycle in range(clock // 16, (end + 15) // 16):
            for phase, foot in ((4, "L"), (16, "R")):
                if clock < cycle * 16 + phase <= end:
                    key = Occurrence(1, 1, cycle, foot)
                    events.append(Event(key, step, "sand" if step == 2 else "stone"))
        clock = end
    return clock, tuple(events)


def reference(start, distances):
    """Walk single quanta from the beginning. No boundary or replay helper."""
    now = start
    log = []
    for index, count in enumerate(distances):
        for _ in range(count):
            now += 1
            if now % 16 == 4:
                key = Occurrence(1, 1, now // 16, "L")
            elif now % 16 == 0:
                key = Occurrence(1, 1, now // 16 - 1, "R")
            else:
                continue
            log.append(Event(key, index + 1, ("stone", "sand", "stone")[index]))
    return now, tuple(log)


class CounterSink:
    """A process-local recipient outside the rewindable state."""
    def __init__(self):
        self.processed = {}
        self.count = 0

    def deliver(self, events):
        for event in events:
            if event.key in self.processed:
                check(self.processed[event.key] == event, "confirmed conflict", event)
                continue
            self.count += 1
            self.processed[event.key] = event


class View:
    def __init__(self):
        self.visible = {}
        self.serial = 0

    def revise(self, events):
        desired = {event.key for event in events}
        check(len(desired) == len(events), "occurrence collision", events)
        changes = 0
        for key in self.visible.keys() - desired:
            del self.visible[key]
            changes += 1
        for event in events:
            existing = self.visible.get(event.key)
            if existing is None:
                self.serial += 1
                self.visible[event.key] = (self.serial, event)
                changes += 1
            elif existing[1] != event:
                self.visible[event.key] = (existing[0], event)
                changes += 1
        return changes


def replay(prefix, predicted):
    finish, suffix = intervals(prefix.clock, predicted[prefix.step:], prefix.step + 1)
    return finish, prefix.events + suffix


def verify_view(view, before, desired, operations, context):
    wanted = {e.key: e for e in desired}
    actual = {k: event for k, (_, event) in view.visible.items()}
    check(actual == wanted, "wrong visible effects", context)
    minimum = sum(before.get(k) != wanted.get(k) for k in before.keys() | wanted.keys())
    check(operations == minimum, "nonminimal edits", context, operations, minimum)


def examples():
    check(intervals(15, (1,))[1] and not intervals(13, (1,))[1], "residual")
    original = intervals(3, (1, 1, 0))[1]
    shifted = replay(Prefix(1, 3, ()), (1, 1, 0))[1]
    check(original == (Event(Occurrence(1, 1, 0, "L"), 1, "stone"),)
          and shifted == (Event(Occurrence(1, 1, 0, "L"), 2, "sand"),), "retiming")
    twice = intervals(0, (32,))[1]
    check([(e.key.cycle, e.key.foot) for e in twice] ==
          [(0, "L"), (0, "R"), (1, "L"), (1, "R")], "seam")
    sink = CounterSink()
    sink.deliver(twice + twice)
    check(sink.count == 4, "retransmission")
    sink.deliver((twice[0]._replace(key=Occurrence(2, 1, 0, "L")),
                  twice[0]._replace(key=Occurrence(1, 2, 0, "L"))))
    check(sink.count == 6, "new lifetime or action")
    try:
        sink.deliver(shifted)
    except RuntimeError:
        check(sink.count == 6, "conflict already applied")
    else:
        raise RuntimeError("contradictory confirmation accepted")


def run():
    examples()
    schedules = ((1, 2, 3), (2, 1, 2, 3, 3), (3, 1, 3))
    vectors = tuple(product((0, 1, 4, 33), repeat=3))
    faults = dict.fromkeys(("no_fraction", "no_cycle", "repeat_boundary",
                            "first_only", "append_suffix", "step_in_key"), 0)
    witnesses = {}
    cases = packets = accepted = work = edits = confirmed = 0
    for start, predicted, truth in product((0, 3, 13, 15), vectors, vectors):
        # The server produces a complete message for each contiguous prefix.
        server = [Prefix(k, *intervals(start, truth[:k])) for k in range(4)]
        final = [reference(start, truth[:k]) for k in range(4)]
        expected = [reference(start, truth[:k] + predicted[k:]) for k in range(4)]
        initial = intervals(start, predicted)
        check(initial == expected[0], "initial prediction", start, predicted)
        for schedule in schedules:
            cases += 1
            view = View()
            sink = CounterSink()
            cursor = 0
            current = initial
            verify_view(view, {}, expected[0][1], view.revise(initial[1]), cases)
            check(sink.count == 0, "premature delivery", cases)
            failed = set()
            for position, incoming in enumerate(schedule):
                packets += 1
                message = server[incoming]
                before = view.visible.copy()
                old = {k: event for k, (_, event) in before.items()}
                operations = 0
                context = (start, predicted, truth, schedule, incoming)
                if incoming > cursor:
                    cursor = incoming
                    accepted += 1
                    work += len(predicted) - cursor
                    current = replay(message, predicted)
                    operations = view.revise(current[1])
                    edits += operations
                    sink.deliver(message.events)

                    # Negative controls share the correct pre-correction state.
                    wanted = expected[cursor]
                    if replay(message._replace(clock=message.clock // 4 * 4), predicted)[1] != wanted[1]:
                        failed.add("no_fraction")
                    if replay(message._replace(clock=message.clock % 16), predicted)[1] != wanted[1]:
                        failed.add("no_cycle")
                    wrong_clock, wrong_events = intervals(message.clock, predicted[cursor - 1:], cursor)
                    if (wrong_clock, message.events + wrong_events) != wanted:
                        failed.add("repeat_boundary")
                    if initial[1] != wanted[1]:
                        failed.add("first_only")
                    appended = list(old) + [e.key for e in wanted[1] if e.step > cursor]
                    if len(appended) != len(set(appended)):
                        failed.add("append_suffix")
                    keyed = {(e.key, e.step): serial for serial, e in before.values()}
                    if any(e.key in before and keyed.get((e.key, e.step)) != before[e.key][0]
                           for e in wanted[1]):
                        failed.add("step_in_key")
                    for name in failed:
                        witnesses.setdefault(name, context)

                check(cursor == max(schedule[:position + 1]), "confirmation regressed", context)
                check(current == expected[cursor], "ordered timeline", context, current)
                check((server[cursor].clock, server[cursor].events) == final[cursor],
                      "authoritative prefix", context)
                check(sink.count == len(final[cursor][1])
                      and tuple(sink.processed.values()) == final[cursor][1], "irreversible", context)
                # Also send stale or repeated events straight to the recipient.
                sink.deliver(message.events)
                check(sink.count == len(final[cursor][1]), "duplicate delivery", context)
                verify_view(view, old, expected[cursor][1], operations, context)
                for key in before.keys() & view.visible.keys():
                    check(before[key][0] == view.visible[key][0], "recreated", context, key)
            check(cursor == 3, "incomplete trace", schedule)
            confirmed += sink.count
            for name in failed:
                faults[name] += 1

    check(cases == 49152 and packets == 180224 and accepted == 98304 and work == 65536, "coverage")
    print(f"cases={cases} packets={packets} accepted={accepted} replay_steps={work}")
    print(f"visible_edits_after_prediction={edits} final_confirmed_events={confirmed}")
    for name, count in faults.items():
        check(count > 0, "negative control escaped", name)
        print(f"{name} cases={count} first(start,predicted,truth,schedule,ack)={witnesses[name]}")
    print("PASS")


if __name__ == "__main__":
    run()
