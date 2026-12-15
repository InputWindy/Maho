"""Fixed-step support and delayed feedback study, docs/PLATFORM_SUPPORT_AND_FEEDBACK.md."""
from collections import Counter
from itertools import product
from typing import NamedTuple


class Case(NamedTuple):
    wall: int
    limit: int
    release: bool  # detach on a shortened carry even when still supported
    p: int
    delays: tuple


class Mark(NamedTuple):
    key: tuple  # actor, lifetime, continuous action, cycle, foot
    step: int
    x: int  # world coordinate at the crossing


class Frame(NamedTuple):
    memory: tuple  # (sample step, shortened), (0, None) before the first delivery
    route: str | None
    cost: int | None
    owner: int | None  # 0 or 1, neither applies at step 1
    balance: int
    base: int
    carry: int  # actor 0 actual displacement during the platform phase
    attached: bool
    offset: int  # actor 0 minus platform after carry, even if detached
    walked: int  # actor 0 actual self-propelled displacement
    touch: tuple  # carry, walk
    shortened: tuple
    centers: tuple  # final world coordinates in actor order
    clocks: tuple
    marks: tuple
    report: bool | None
    pending: tuple  # undelivered (sample step, shortened) in sample order


def check(ok, *context):
    if not ok:
        raise RuntimeError(context)


def cases():
    for row in product((1, 2, 3, 5), range(3), (False, True), (1, 3), product((1, 2, 3), repeat=3)):
        yield Case(*row)


def reference(case):
    """Walk one cell at a time. Consult the full record at each decision."""
    frames, history = [], []
    attached = True
    x = [0, 0]
    clocks = [3, 3]
    for step, delta in enumerate((2, case.p - 2, 3 - case.p, -2), 1):
        memory = max(((s, b) for s, b, due in history if due <= step), default=(0, None))
        route = cost = owner = None
        if step > 1:
            if memory[1]:
                route, cost, owner = "detour", 4, 1
            else:
                route, cost, owner = "direct", 3, 0

        carry = walked = 0
        attempted = attached and delta != 0
        hit, blocked = [False, False], [False, False]
        if attempted:
            sign = 1 if delta > 0 else -1
            for _ in range(abs(delta)):
                if sign > 0 and x[0] == case.wall:
                    hit[0] = blocked[0] = True
                    break
                x[0] += sign
                carry += sign
                if x[0] == case.wall:
                    hit[0] = True
        x[1] += delta
        base = (2, case.p, 3, 1)[step - 1]
        offset = x[0] - base
        if x[0] < base - case.limit or (case.release and blocked[0]):
            attached = False

        marks = ()
        if owner is not None:
            if owner == 0 and x[0] == case.wall:
                hit[1] = blocked[1] = True
            else:
                x[owner] += 1
                if owner == 0:
                    walked = 1
                    hit[1] = x[0] == case.wall
                clocks[owner] += 1
                if clocks[owner] == 4:
                    marks = (Mark((owner, 1, 1, 0, "L"), step, x[owner]),)
        report = any(blocked) if attempted or owner == 0 else None
        if step < 4 and report is not None:
            history.append((step, report, step + case.delays[step - 1]))
        pending = tuple((s, b) for s, b, due in history if due > step)
        frames.append(Frame(memory, route, cost, owner, 4 - step, base, carry, attached,
                            offset, walked, tuple(hit), tuple(blocked), tuple(x), tuple(clocks),
                            marks, report, pending))
    return tuple(frames)


def segment(x, distance, wall):
    end = min(x + distance, wall)
    return end - x, distance > 0 and end == wall, end != x + distance


def advance(case, step, prev, base, *, reverse=False):
    """Use the supplied absolute platform sample and the previous complete boundary."""
    arrivals, pending = [], []
    for sample, blocked in prev.pending:
        queue = arrivals if sample + case.delays[sample - 1] == step else pending
        queue.append((sample, blocked))
    memory = prev.memory
    for record in reversed(arrivals) if reverse else arrivals:
        if record[0] > memory[0]:
            memory = record

    owner = route = cost = None
    balance = prev.balance
    if step > 1:
        cost, route = min((6 if memory[1] else 3, "direct"), (4, "detour"))
        owner = 0 if route == "direct" else 1
        check(balance > 0, case, step, "empty pool")
        balance -= 1

    delta = base - prev.base
    attempt = delta if prev.attached else 0
    carry, hit_base, short_base = segment(prev.centers[0], attempt, case.wall)
    carried = prev.centers[0] + carry
    offset = carried - base
    attached = prev.attached and offset >= -case.limit and not (short_base and case.release)
    walk, hit_walk, short_walk = segment(carried, int(owner == 0), case.wall)
    centers = (carried + walk, prev.centers[1] + delta + int(owner == 1))
    clocks = (prev.clocks[0] + walk, prev.clocks[1] + int(owner == 1))
    marks = tuple(Mark((i, 1, 1, 0, "L"), step, centers[i]) for i in (0, 1)
                  if prev.clocks[i] < 4 <= clocks[i])
    report = (short_base or short_walk) if attempt or owner == 0 else None
    if step < 4 and report is not None:
        pending.append((step, report))
    return Frame(memory, route, cost, owner, balance, base, carry, attached, offset, walk,
                 (hit_base, hit_walk), (short_base, short_walk), centers, clocks, marks,
                 report, tuple(pending))


def simulate(case, *, reverse=False):
    prev = Frame((0, None), None, None, None, 3, 0, 0, True, 0, 0, (False, False),
                 (False, False), (0, 0), (3, 3), (), None, ())
    frames = []
    for step, base in enumerate((2, case.p, 3, 1), 1):
        prev = advance(case, step, prev, base, reverse=reverse)
        frames.append(prev)
    return tuple(frames)


def examples():
    narrow = Case(1, 0, False, 1, (1, 1, 1))
    edge = narrow._replace(limit=1)
    for trial, supported in ((edge, True), (narrow, False), (edge._replace(release=True), False)):
        a, b, *_ = simulate(trial)
        check(a.carry == 1 and a.offset == -1 and a.attached == supported
              and a.report is True and a.clocks == (3, 3) and not a.marks, "support", trial)
        check(b.owner == 1 and b.centers[0] == (0 if supported else 1)
              and b.report is (False if supported else None), "return", trial)
    exact = edge._replace(wall=2)
    a, b, *_ = simulate(exact)
    check(a.touch == (True, False) and a.report is False and b.owner == 0
          and b.carry == -1 and b.marks == (Mark((0, 1, 1, 0, "L"), 2, 2),), "endpoint")
    for trial in (edge, exact):
        late = simulate(trial._replace(delays=(2, 1, 1)), reverse=True)
        check(late[1].owner == 0 and late[2].memory == (2, False), "same arrival", trial)
    stale = simulate(edge._replace(delays=(3, 1, 2)))
    check(stale[1].walked == 1 and stale[1].touch[1] and stale[3].memory == (2, False),
          "late old report")


def controls(case, frames, counts, witnesses):
    # Reuse the correct physical prefix only until the first different allocation.
    # Before that point a change to feedback alone cannot change either motion.
    for policy in ("touch", "missing_as_clear", "last_callback", "early"):
        records = []
        seen = set()

        def compare(step, field, wanted, actual):
            if actual != wanted and field not in seen:
                seen.add(field)
                counts[policy, field] += 1
                witnesses.setdefault((policy, field), (case, step, wanted, actual))

        for step, frame in enumerate(frames, 1):
            delivered = [(s, b, due) for s, b, due in records if due <= step]
            if policy == "last_callback":
                # Newest first within a batch. The oldest callback then overwrites it.
                latest = max(delivered, key=lambda r: (r[2], -r[0]), default=(0, None, 0))
            else:
                latest = max(delivered, default=(0, None, 0))
            memory = latest[:2]
            compare(step, "memory", frame.memory, memory)
            if step > 1:
                owner = 1 if memory[1] else 0
                compare(step, "owner", frame.owner, owner)
                if owner != frame.owner:
                    break
            report = frame.report
            if policy == "touch" and report is not None:
                report = any(frame.touch)
            if policy == "missing_as_clear" and report is None:
                report = False
            compare(step, "report", frame.report, report)
            if step < 4 and report is not None:
                delay = 1 if policy == "early" else case.delays[step - 1]
                records.append((step, report, step + delay))


def compare_policies(grid):
    first = Counter()
    example = None
    pairs = 0
    for case in grid:
        if case.release:
            continue
        pairs += 1
        slide = simulate(case)
        release = simulate(case._replace(release=True))
        for field in ("attached", "centers", "marks", "owner"):
            for step, (a, b) in enumerate(zip(slide, release, strict=True), 1):
                x, y = getattr(a, field), getattr(b, field)
                if x != y:
                    first[field, step] += 1
                    if field == "owner" and example is None:
                        example = case, step, x, y
                    break
    check(pairs == 648, "support pairs")
    print("support_pairs", pairs)
    for field, expected in (("attached", 297), ("centers", 262), ("marks", 52), ("owner", 30)):
        steps = tuple(first[field, step] for step in range(1, 5))
        check(sum(steps) == expected, field, steps)
        if field == "owner":
            check(steps == (0, 0, 18, 12), "first owner change", steps)
        print(field, "different_pairs", sum(steps), "first_step_counts", steps)
    print("first_owner_change(case,step,slide,release)", example)


def run():
    examples()
    counts, witnesses = Counter(), {}
    grid = tuple(cases())
    check(len(grid) == len(set(grid)) == 1296, "grid")
    detached = no_sample = 0
    for case in grid:
        expected = reference(case)
        for reverse in (False, True):
            trace = simulate(case, reverse=reverse)
            for step, (a, b) in enumerate(zip(expected, trace, strict=True), 1):
                if a != b:
                    for field, x, y in zip(Frame._fields, a, b):
                        check(x == y, case, reverse, step, field, x, y)
        detached += not expected[-1].attached
        no_sample += sum(f.report is None for f in expected)
        controls(case, expected, counts, witnesses)
    print(f"cases={len(grid)} traces={2 * len(grid)} detached={detached} no_sample_steps={no_sample}")
    for key, first in witnesses.items():
        print(*key, "cases", counts[key], "first(case,step,expected,control)", first)
    for policy in ("touch", "missing_as_clear", "last_callback", "early"):
        check(counts[policy, "owner"] > 0, "control escaped", policy)
    compare_policies(grid)
    print("PASS")


if __name__ == "__main__":
    run()
