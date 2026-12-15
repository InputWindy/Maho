"""Reproduce docs/AI_ROUTE_EXPERIMENT.md. Standalone integer model, no engine input."""
from collections import Counter, defaultdict
from heapq import heappop, heappush
from itertools import product

INITIAL = (3, 3)
PRICES = tuple(product(range(6), repeat=2))
STEPS = range(1, 5)


def check(ok, witness):
    if not ok:
        raise RuntimeError(witness)


def solve(price):
    """Search the directed diamond. Route names order equal-price solutions."""
    x, y = price
    edges = {"S": (("A", 2), ("B", x)), "A": (("G", 2),), "B": (("G", y),)}
    queue = [(0, "S")]
    while queue:
        cost, path = heappop(queue)
        if path[-1] == "G":
            return path[1]
        for dest, weight in edges[path[-1]]:
            heappush(queue, (cost + weight, path + dest))
    raise RuntimeError("diamond disconnected")


def oracle(price):
    return "B" if sum(price) < 4 else "A"


def certified(price, potentials):
    x, y = price
    return any(x >= p and y >= 4 - p for p in potentials)


def static_comparison():
    # A never changes. All methods start from the same original publication.
    policies = {
        "search": lambda pair: False,
        "corridor": lambda pair: True,
        "no_drop": lambda pair: all(a >= b for a, b in zip(pair, INITIAL)),
        "p3": lambda pair: certified(pair, (3,)),
        "p2": lambda pair: certified(pair, (2,)),
        "p123": lambda pair: certified(pair, (1, 2, 3)),
    }
    expected = {"search": 0, "corridor": 36, "no_drop": 9, "p3": 15,
                "p2": 16, "p123": 22}
    print("policy retained searched wrong max_extra")
    for name, retain in policies.items():
        accepted = 0
        failures = {}
        for price in PRICES:
            use_old = retain(price)
            accepted += use_old
            route = "A" if use_old else solve(price)
            if route != oracle(price):
                failures[price] = abs(4 - sum(price))
        print(name, accepted, len(PRICES) - accepted, len(failures),
              max(failures.values(), default=0))
        check(accepted == expected[name], (name, accepted))
        if name == "corridor":
            check(len(failures) == 10 and failures.get((0, 3)) == 1
                  and failures.get((0, 0)) == 4, failures)
        else:
            check(not failures, (name, failures))
    check(not certified((0, 4), (1, 2, 3)) and solve((0, 4)) == "A",
          "loss of all original certificates does not prove a better path")


def replay(prices, delays, reverse=False):
    # All reports are complete. A newer one supersedes any older one.
    schedule = [(i + delays[i - 1], i, prices[i]) for i in (1, 2)]
    callbacks = schedule[::-1] if reverse else schedule
    latest = (0, INITIAL)
    last_arrival = INITIAL
    history = ()
    for step in STEPS:
        batch = [(sample, pair) for due, sample, pair in callbacks if due == step]
        history += (tuple(sorted(batch)),)
        for sample, pair in batch:
            last_arrival = pair
            if sample > latest[0]:
                latest = (sample, pair)
        # Independent reference: filter by delivery deadline, not by callback order.
        version = max(i for i in (0, 1, 2) if i == 0 or i + delays[i - 1] <= step)
        check(latest == (version, prices[version]), (history, latest, version))
        current = latest[1]
        route = "A" if certified(current, (1, 2, 3)) else solve(current)
        check(route == oracle(prices[version]), (history, route, prices, version))
        # Only the deliberate privileged control reads the true, unpublished value.
        yield history, route, solve(last_arrival), solve(prices[min(step, 2)])


def time_comparison():
    groups = defaultdict(lambda: (set(), set(), set()))
    counts = Counter()
    for first, second in product(PRICES, repeat=2):
        prices = (INITIAL, first, second)
        for delays in product(range(3), repeat=2):
            traces = [list(replay(prices, delays, reverse)) for reverse in (False, True)]
            for regular, reverse in zip(*traces):
                check(regular[:2] == reverse[:2], (prices, delays, regular, reverse))
                counts["callback_order_changes"] += regular[2] != reverse[2]
                for history, route, last, live in (regular, reverse):
                    counts["checks"] += 1
                    counts["last_wrong"] += last != route
                    counts["live_wrong"] += live != route
                    for bucket, value in zip(groups[history], (route, last, live)):
                        bucket.add(value)
    splits = tuple(sum(len(group[i]) > 1 for group in groups.values()) for i in range(3))
    print("checks", counts["checks"], "histories", len(groups),
          "split_histories(canonical,last,live)", splits)
    print("last_wrong", counts["last_wrong"], "live_wrong", counts["live_wrong"],
          "callback_order_changes", counts["callback_order_changes"])
    check(counts["checks"] == 36 ** 2 * 9 * 2 * 4, counts)
    # Each price has 10 B outcomes and 26 A outcomes among 36 alternatives.
    # Among 9 delay pairs, one reverses delivery and two deliver together.
    opposite = 2 * 10 * 26
    check(counts["callback_order_changes"] == opposite * (3 + 2), counts)
    check(counts["last_wrong"] == opposite * (2 * 2 + 3 + 2), counts)
    check(splits == (0, opposite * (3 + 2), 1 + (1 + 2 * 36) + 3 * 36), splits)
    missed_first = 2 * 3 * 10 * 36
    missed_second = 2 * (2 * opposite + 10 * 36)
    missed_third = 3 * opposite
    check(counts["live_wrong"] == 2 * (missed_first + missed_second + missed_third), counts)


def witness():
    def routes(first, second, delays):
        trace = replay((INITIAL, first, second), delays)
        return tuple("".join(column) for column in list(zip(*trace))[1:])

    unchanged = routes(INITIAL, INITIAL, (2, 2))
    hidden = routes((0, 3), (0, 3), (2, 2))
    delayed = routes((0, 3), INITIAL, (2, 0))
    print("routes(canonical,last,live)", "unchanged", unchanged, "hidden", hidden,
          "late_old", delayed)
    check(unchanged == ("AAAA", "AAAA", "AAAA"), unchanged)
    check(hidden == ("AABB", "AABB", "BBBB"), hidden)
    check(delayed == ("AAAA", "AABB", "BAAA"), delayed)


if __name__ == "__main__":
    static_comparison()
    time_comparison()
    witness()
    print("PASS")
