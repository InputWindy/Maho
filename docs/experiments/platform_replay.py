"""Three-step platform study in docs/PLATFORM_REPLAY_EXPERIMENT.md (Python 3.10+)."""
from collections import Counter
from itertools import product
from pathlib import Path
from runpy import run_path
from typing import NamedTuple

# Keep the original studies independently runnable, including under python -I.
HERE = Path(__file__).resolve().parent
solve = run_path(str(HERE / "ai_route.py"))["solve"]
animation = run_path(str(HERE / "animation_replay.py"))
intervals, View, CounterSink = (animation[k] for k in ("intervals", "View", "CounterSink"))


class Trial(NamedTuple):
    priority: str  # first in logical order at each step, actors 0 and 1
    completion: str
    wall: int | None
    start: int
    due: int
    truth: int
    guess: int
    schedule: tuple


class Mark(NamedTuple):
    key: tuple  # actor, lifetime, continuous action, cycle, foot
    step: int
    x: int  # world coordinate at the instant of crossing


class Motion(NamedTuple):
    carried: int
    end: int
    walked: int
    carry_contact: bool
    walk_contact: bool
    shortened: bool


class Frame(NamedTuple):
    observation: tuple  # latest delivered (sample step, direction) for actor 0
    requests: tuple  # (route, cost, requested distance) in actor order
    decisions: tuple  # (actor, outcome, balance after) in logical order
    platform: int
    contact: tuple
    clocks: tuple
    marks: tuple


def check(ok, *context):
    if not ok:
        raise RuntimeError(context)


def reference(case, direction):
    """Start at zero, integrate each grid cell directly in world space."""
    positions, clocks = [0, 0], [case.start] * 2
    frames = []
    for step, delta in enumerate((1, direction, -1), 1):
        sample = (2, case.truth) if step >= case.due else (0, 1)
        alternate = 3 if sample[1] < 0 else 6
        original = ("A", 4, 2)
        requests = (("B", alternate, 3) if alternate < 4 else original, original)
        owner = int(case.priority[step - 1])
        facts = ((owner, "paid", 3 - step), (1 - owner, "occupied", 3 - step))
        motions, marks = [], []
        for actor in (0, 1):
            positions[actor] += delta
            start = positions[actor]
            reached = blocked = False
            if actor == owner:
                for _ in range(requests[actor][2]):
                    if positions[actor] == case.wall:
                        blocked = True
                        break
                    positions[actor] += 1
                    reached = positions[actor] == case.wall
                    clocks[actor] += 1
                    cycle, phase = divmod(clocks[actor], 16)
                    if phase in (0, 4):
                        key = (actor, 1, 1, cycle - (phase == 0), "L" if phase else "R")
                        marks.append(Mark(key, step, positions[actor]))
            end = positions[actor]
            motions.append(Motion(start, end, end - start, start == case.wall, reached, blocked))
        base = (1, 1 + direction, direction)[step - 1]
        frames.append(Frame(sample, requests, facts, base, tuple(motions), tuple(clocks), tuple(marks)))
    return tuple(frames)


def request(observation):
    price = (0, 3) if observation[1] == -1 else (3, 3)
    route = solve(price)
    return (route, 4, 2) if route == "A" else (route, sum(price), 3)


def advance(case, step, previous, base):
    sample = (2, case.truth) if step == case.due else previous.observation
    first = int(case.completion[step - 1])
    arrived = {i: request(sample if i == 0 else (0, 1)) for i in (first, 1 - first)}
    owner = None
    balance = previous.decisions[-1][2]
    facts = []
    for actor in sorted(arrived, key=lambda i: i != int(case.priority[step - 1])):
        if owner is None:
            check(balance > 0, "empty pool", case, step)
            balance -= 1
            owner = actor
            facts.append((actor, "paid", balance))
        else:
            facts.append((actor, "occupied", balance))

    motions, clocks, marks = [], [], []
    for actor, old in enumerate(previous.contact):
        carried = old.end + base - previous.platform
        check(case.wall is None or carried <= case.wall, "unsupported carry", case, step)
        intent = arrived[actor][2] if actor == owner else 0
        walk = intent if case.wall is None else min(intent, case.wall - carried)
        end = carried + walk
        motions.append(Motion(carried, end, walk, carried == case.wall,
                              walk > 0 and end == case.wall, walk < intent))
        clock = previous.clocks[actor]
        finish, events = intervals(clock, (walk,), step)
        clocks.append(finish)
        for event in events:
            key = event.key
            crossing = key.cycle * 16 + (4 if key.foot == "L" else 16)
            marks.append(Mark((actor, *key), step, carried + crossing - clock))
    return Frame(sample, (arrived[0], arrived[1]), tuple(facts), base, tuple(motions),
                 tuple(clocks), tuple(marks))


def simulate(case, direction):
    rest = Motion(0, 0, 0, False, False, False)
    prev = Frame((0, 1), (), ((None, "initial", 3),), 0, (rest, rest), (case.start,) * 2, ())
    frames = []
    for step, base in enumerate((1, 1 + direction, direction), 1):
        prev = advance(case, step, prev, base)
        frames.append(prev)
    return tuple(frames)


def events(frames):
    return tuple(e for frame in frames for e in frame.marks)


def compare(frames, expected, case, stage):
    for step, (actual, wanted) in enumerate(zip(frames, expected, strict=True), 1):
        if actual != wanted:
            for field, a, b in zip(Frame._fields, actual, wanted):
                check(a == b, case, stage, step, field, a, b)


class Client:
    def __init__(self, prediction):
        self.frames = prediction
        self.view = View()
        self.view.revise(events(prediction))
        self.sink = CounterSink()
        self.cursor = self.work = 0

    def snapshot(self):
        return (self.frames, self.cursor, self.work, self.view.serial, self.view.visible.copy(),
                self.sink.count, self.sink.processed.copy())

    def correct(self, case, prefix, samples):
        ack = len(prefix)
        if ack <= self.cursor:
            return "old"
        suffix = range(ack + 1, 4)
        if any(step not in samples for step in suffix):
            return "missing_platform"
        new = list(prefix)
        for step in suffix:
            new.append(advance(case, step, new[-1], samples[step]))
            self.work += 1
        self.frames = tuple(new)
        self.cursor = ack
        self.view.revise(events(new))
        self.sink.deliver(events(prefix))
        return "accepted"


def verify_effects(client, expected, before, case):
    visible = client.view.visible
    check({k: e for k, (_, e) in visible.items()} == {e.key: e for e in events(expected)},
          case, "visible", client.cursor)
    check(len({serial for serial, _ in visible.values()}) == len(visible), case, "serial collision")
    for key in before.keys() & visible.keys():
        check(before[key][0] == visible[key][0], case, "recreated", key)
    confirmed = events(expected[:client.cursor])
    check(client.sink.count == len(confirmed) and tuple(client.sink.processed.values()) == confirmed,
          case, "confirmation", client.cursor)


def examples():
    case = Trial("000", "111", 5, 0, 4, -1, 1, (1, 1, 3, 2))
    left = (0, 1, 1, 0, "L")
    for wall, predicted, actual in ((5, (2, 1, 1), (2, 2, 2)), (4, (2, 0, 1), (2, 2, 1)),
                                    (None, (2, 2, 2), (2, 2, 2))):
        for direction, walk in ((1, predicted), (-1, actual)):
            trial = case._replace(wall=wall)
            trace = simulate(trial, direction)
            oracle = reference(trial, direction)
            check(tuple(f.contact[0].walked for f in oracle) == walk, "reference", wall, direction)
            check(tuple(f.contact[0].walked for f in trace) == walk, "candidate", wall, direction)
            compare(trace, oracle, trial, "example")
            if direction == -1:
                expected = (Mark(left, 2, 4),)
            elif wall == 4:
                expected = ()
            else:
                expected = (Mark(left, 3, 5),) if wall == 5 else (Mark(left, 2, 6),)
            check(events(trace) == expected, "footprint", wall, direction, trace)
    late = simulate(case, -1)
    earlier = simulate(case._replace(due=3), -1)
    check(earlier[:2] == late[:2] and earlier[2].requests[0][2] == 3
          and late[2].requests[0][2] == 2, "delivery")
    check(simulate(case._replace(completion="000"), -1) == late, "completion")


def run():
    examples()
    orders = tuple("".join(bits) for bits in product("01", repeat=3))
    schedules = ((1, 1, 3, 2), (2, 1, 3, 3))
    totals, failures, witnesses = Counter(), Counter(), {}
    grid = product(orders, orders, (5, 4, None), (0, 3, 15), (4, 3, 2), (-1, 1), (1, -1), schedules)
    for row in grid:
        case = Trial(*row)
        totals["cases"] += 1
        truth = reference(case, case.truth)
        server = simulate(case, case.truth)
        compare(server, truth, case, "authority")
        prediction = simulate(case, case.guess)
        predicted = reference(case, case.guess)
        compare(prediction, predicted, case, "prediction")
        client = Client(prediction)
        verify_effects(client, predicted, {}, case)

        # Isolate the first bad read for each control, without propagating bad state.
        def fault(name, step, field, wanted, wrong):
            if wanted != wrong:
                failures[name] += 1
                witnesses.setdefault(name, (case, step, field, wanted, wrong))
                return True
            return False

        for step, frame in enumerate(truth, 1):
            if fault("completion", step, "owner", frame.decisions[0][0],
                     int(case.completion[step - 1])):
                break
        fault("privileged", 2, "request", truth[1].requests[0], request((2, case.truth)))
        world = tuple(case.start + abs(m.end) for m in truth[0].contact)
        fault("world_clock", 1, "clocks", truth[0].clocks, world)
        boundary = case.schedule[0]
        for step in range(boundary + 1, 4):
            # Restore the correct previous frame, but read the predicted absolute target.
            previous = truth[step - 2]
            delta = prediction[step - 1].platform - previous.platform
            carried = tuple(m.end + delta for m in previous.contact)
            wanted = tuple(m.carried for m in truth[step - 1].contact)
            if fault("stale_platform", step, "carried", wanted, carried):
                if case.wall is not None and max(carried) > case.wall:
                    totals["unsupported"] += 1
                else:
                    totals["wrong_carry"] += 1
                break

        initial = client.view.visible.copy()
        keyed = {(e.key, e.step): serial for serial, e in initial.values()}
        after = {e.key: e for e in events(truth)}
        shared = initial.keys() & after.keys()
        totals["added"] += bool(after.keys() - initial.keys())
        totals["removed"] += bool(initial.keys() - after.keys())
        totals["changed"] += any(initial[k][1] != after[k] for k in shared)
        totals["retimed"] += any(initial[k][1].step != after[k].step for k in shared)
        for e in events(truth):
            if e.key in shared and fault("step_in_key", e.step, "serial", initial[e.key][0],
                                         keyed.get((e.key, e.step))):
                break

        for index, ack in enumerate(case.schedule):
            prefix = server[:ack]
            samples = {s: server[s - 1].platform for s in range(ack + 1, 4)}
            before = client.snapshot()
            prior_ack = client.cursor
            prior_view = client.view.visible.copy()
            if index == 0:
                for missing in samples:
                    incomplete = {s: x for s, x in samples.items() if s != missing}
                    result = client.correct(case, prefix, incomplete)
                    check(result == "missing_platform" and client.snapshot() == before,
                          case, "partial replay", missing)
                    totals["rejections"] += 1
            status = client.correct(case, prefix, samples)
            if ack <= prior_ack:
                check(status == "old" and client.snapshot() == before, case, "stale", ack)
            else:
                check(status == "accepted", case, ack)
                totals["accepted"] += 1
            check(client.cursor == max(case.schedule[:index + 1])
                  and client.work == 3 - boundary, case, "boundary", ack)
            compare(client.frames, truth, case, ("replay", ack))
            verify_effects(client, truth, prior_view, case)
            client.sink.deliver(events(prefix))  # bypass sender filtering for retransmissions
            verify_effects(client, truth, prior_view, case)
        totals["replay_steps"] += client.work
        totals["confirmed"] += client.sink.count

    check(totals["cases"] == 13824 and totals["accepted"] == 27648
          and totals["replay_steps"] == totals["rejections"] == 20736, "coverage", totals)
    check((totals["added"], totals["removed"], totals["changed"], totals["retimed"]) ==
          (816, 672, 4992, 192), "correction coverage", totals)
    # Ack 2, truth -1, guess +1. At wall 4 either repeat winner can be carried through.
    # At wall 5 only actor 0 winning twice with immediate delivery can cross.
    check(totals["unsupported"] == (2 * 3 + 1) * 2 * 8 * 3
          and totals["wrong_carry"] + totals["unsupported"] == failures["stale_platform"]
          and totals["wrong_carry"] == 6576, "carry coverage", totals)
    check(failures["completion"] == 13824 * 7 // 8 and failures["privileged"] == 13824 // 3
          and failures["world_clock"] == 13824 and failures["stale_platform"] == 6912
          and failures["step_in_key"] == totals["retimed"] > 0, "controls", failures)
    print(" ".join(f"{key}={value}" for key, value in totals.items()))
    for name in sorted(failures):
        print(name, "cases", failures[name], "first(case,step,field,expected,control)", witnesses[name])
    print("PASS")


if __name__ == "__main__":
    run()
