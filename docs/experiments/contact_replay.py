"""Which initial velocities determine the actor's replay? See CONTACT_REPLAY_SCOPE.md."""
from collections import Counter
from fractions import Fraction
from itertools import combinations, product, zip_longest
from typing import NamedTuple

SPEEDS = (-2, 0, 2)


class Replay(NamedTuple):
    events: tuple  # (time, left body index, impulse on the right body)
    x: tuple
    speed: tuple
    progress: Fraction


def check(ok, *context):
    if not ok:
        raise RuntimeError(context)


def advance(x, speed, h):
    """Adjacent, unit-mass elastic impacts on (0,h]. No simultaneous contacts."""
    t = progress = Fraction(0)
    events = []
    driving = True
    while t < h:
        hits = []
        for i in range(len(x) - 1):
            closing = speed[i] - speed[i + 1]
            if closing > 0:
                dt = Fraction(x[i + 1] - x[i], closing)
                if t + dt <= h:
                    hits.append((dt, i, closing))
        dt = min(hits)[0] if hits else h - t
        check(dt > 0, "time", t, x, speed)
        x = tuple(p + u * dt for p, u in zip(x, speed))
        check(x == tuple(sorted(x)), "penetration", x)
        if driving:
            progress += speed[0] * dt
        t += dt
        if hits:
            _, i, impulse = min(hits)
            check(x.count(x[i]) == 2 and x[i] == x[i + 1], "contact", x)
            events.append((t, i, impulse))
            speed[i] -= impulse
            speed[i + 1] += impulse
            if i == 0:
                driving = False
    return Replay(tuple(events), x, tuple(speed), progress)


def solve(b, d, h, v, w):
    return advance((0, b, b + d), [2, v, w], h)


def reference(b, d, h, v, w):
    # Free trajectories cross. Spatial rank gives the physical identity.
    lines = ((0, 2), (b, v), (b + d, w))
    crossings = []
    for (p, u), (q, s) in combinations(lines, 2):
        if p + u * h >= q + s * h:
            t = Fraction(q - p, u - s)
            position = p + u * t
            left = sum(x + speed * t < position for x, speed in lines)
            crossings.append((t, left, u - s))
    # Ties at h are ordered by outgoing velocity.
    end = sorted((x + u * h, u) for x, u in lines)
    x, speed = zip(*end)
    reach = min([2 * h] + [Fraction(2 * p, 2 - u) for p, u in lines if u < 2])
    return Replay(tuple(sorted(crossings)), x, speed, reach)


def actor(result):
    return (tuple(e for e in result.events if e[1] == 0), result.x[0],
            result.speed[0], result.progress)


def predict(b, d, h, v=None, w=None):
    """Known speeds form a prefix. Stop when unknown motion could reach rank zero."""
    check(v is not None or w is None, "missing B")
    if v is None:
        if b <= 4 * h:
            return None
        return actor(advance((0,), [2], h))
    if w is None:
        if b + d - 2 * h <= min(2 * h, b + v * h):
            return None
        return actor(advance((0, b), [2, v], h))
    return actor(solve(b, d, h, v, w))


def first_difference(a, b):
    for p, q in zip_longest(a, b):
        if p != q:
            return min(e[0] for e in (p, q) if e is not None)
    return None


def compare(candidate, truth, h, counts):
    a, b = actor(candidate), actor(truth)
    global_time = first_difference(candidate.events, truth.events)
    actor_time = first_difference(a[0], b[0])
    check(global_time == min((e[0] for e in set(candidate.events) ^ set(truth.events)), default=None)
          and actor_time == min((e[0] for e in set(a[0]) ^ set(b[0])), default=None),
          "first divergence", candidate, truth)
    counts["world"] += candidate != truth
    counts["events"] += global_time is not None
    counts["actor"] += a != b
    counts["new"] += not a[0] and bool(b[0])
    counts["impulses"] += tuple(e[2] for e in a[0]) != tuple(e[2] for e in b[0])
    counts["progress"] += a[3] != b[3]
    counts["feet"] += int(a[3]) != int(b[3])
    counts["intent"] += (a[3] < 2 * h) != (b[3] < 2 * h)
    check((actor_time is None) == (a == b), "actor events", a, b)
    if actor_time is not None:
        check(global_time <= actor_time <= h, "time order", candidate, truth)
        counts["indirect"] += global_time < actor_time
        counts["at_end"] += actor_time == h
        counts["later_hit"] += a[0][:1] == b[0][:1]


def verify_scope(geometry, truths, totals):
    # Exact prediction is admitted iff all completions give the same actor trace.
    for size in range(3):
        for prefix in product(SPEEDS, repeat=size):
            worlds = {r for key, r in truths.items() if key[:size] == prefix}
            possibilities = {actor(r) for r in worlds}
            expected = next(iter(possibilities)) if len(possibilities) == 1 else None
            check(predict(*geometry, *prefix) == expected, "scope", geometry, prefix)
            check(len(worlds) == 3 ** (2 - size), "whole world", geometry, prefix)
            totals["prefixes"] += 1
            totals["stop"] += expected is None
    for key in truths:
        size = next(n for n in range(3) if predict(*geometry, *key[:n]) is not None)
        totals[("A", "AB", "ABC")[size]] += 1


def study(geometry, stats, totals):
    h = geometry[2]
    truths, results = {}, {}
    for key in product(SPEEDS, repeat=2):
        start = (2, *key)
        r = results[key] = solve(*geometry, *key)
        truths[key] = reference(*geometry, *key)
        check(r == truths[key], "reference", geometry, key, r, truths[key])
        speed = list(start)
        for t, i, impulse in r.events:
            speed[i] -= impulse
            speed[i + 1] += impulse
            check(impulse > 0 and speed[i + 1] - speed[i] == impulse and
                  sum(speed) == sum(start) and sum(u * u for u in speed) == sum(u * u for u in start),
                  "impact", geometry, key, t)
        check(tuple(speed) == r.speed, "momentum", geometry, key)
        totals["impacts"] += len(r.events)
    verify_scope(geometry, truths, totals)
    for (old_v, old_w), old in results.items():
        edges = {i for _, i, _ in old.events}
        for (v, w), truth in truths.items():
            # Union over the entire old window, even if BC preceded AB.
            connected = (v if 0 in edges else old_v, w if edges == {0, 1} else old_w)
            compare(old, truth, h, stats["A"])
            compare(results[v, old_w], truth, h, stats["AB"])
            compare(results[v, w], truth, h, stats["ABC"])
            compare(results[connected], truth, h, stats["old_graph"])
            totals["pairs"] += 1
            totals["empty_to_contact"] += not old.events and bool(truth.events)
            totals["empty_to_actor"] += not old.events and bool(actor(truth)[0])


def run():
    example = solve(2, 1, 1, 0, -2)
    check(example == Replay(((Fraction(1, 2), 1, 2), (Fraction(3, 4), 0, 4), (1, 1, 2)),
                            (1, 2, 2), (-2, 0, 2), Fraction(3, 2)), "example", example)
    check(predict(2, 1, 1, 0) is None and predict(2, 1, 1, 0, 2) ==
          (((1, 0, 2),), 2, 0, 2), "end contact")
    totals = Counter()
    stats = {name: Counter() for name in ("A", "AB", "ABC", "old_graph")}
    for b, d, h in product((1, 2, 4, 6, 9), (1, 2, 3, 5, 9), (1, 2)):
        if b != d:
            study((b, d, h), stats, totals)
    check(totals["pairs"] == 44 * 81 and totals["prefixes"] == 44 * 13
          and totals["A"] + totals["AB"] + totals["ABC"] == 44 * 9
          and min(totals.values()) > 0, "coverage", totals)
    check(not any(stats["ABC"].values()) and stats["A"]["world"] == 44 * 9 * 8
          and stats["AB"]["world"] == 44 * 9 * 6
          and stats["AB"]["indirect"] == stats["AB"]["actor"], "replay", stats)
    for name in ("A", "AB", "old_graph"):
        c = stats[name]
        check(c["world"] > c["events"] >= c["actor"] >= c["progress"] >= c["feet"]
              >= c["intent"] > 0 and c["at_end"] and c["indirect"] and c["later_hit"], name, c)
    for name, counts in [("total", totals), *stats.items()]:
        print(name, " ".join(f"{key}={value}" for key, value in sorted(counts.items())))
    print("PASS")


if __name__ == "__main__":
    run()
