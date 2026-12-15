"""One visible timetable, two station arrivals. See ROUTE_DECISION_REPLAY.md."""
from collections import Counter
from copy import deepcopy
from itertools import permutations, product
from typing import NamedTuple


class Map(NamedTuple):
    departures: tuple[int, ...]
    wait: int | None
    direct: int | None


class Plan(NamedTuple):
    cost: int
    arrival: int
    route: str


def rank(plan):
    return plan.cost, plan.arrival, ("fast", "slow", "direct").index(plan.route)


class Search:
    """Process the origin and then four platform times, including empty layers."""
    def __init__(self, snapshot):
        self.snapshot = snapshot
        self.work = 0
        self.frontier = {}
        self.best = None

    def advance(self, units):
        for t in range(self.work, min(self.work + units, 5)):
            self.work += 1
            if t == 0:
                self.frontier[1] = Plan(3, 1, "fast")
                self.frontier[3] = Plan(1, 3, "slow")
                if self.snapshot.direct is not None:
                    self.best = Plan(self.snapshot.direct, 4, "direct")
                continue

            prefix = self.frontier.pop(t, None)
            if prefix is None:
                continue
            if t in self.snapshot.departures:
                ride = Plan(prefix.cost + 1, t + 1, prefix.route)
                if self.best is None or rank(ride) < rank(self.best):
                    self.best = ride
            if t < 4 and self.snapshot.wait is not None:
                later = Plan(prefix.cost + self.snapshot.wait, t + 1, prefix.route)
                other = self.frontier.get(t + 1)
                if other is None or rank(later) < rank(other):
                    self.frontier[t + 1] = later

    def result(self):
        return self.best if self.work == 5 else "pending"


def journeys(snapshot):
    # Enumerate full trips in route priority order. No merging or unit wait arcs.
    for route, arrival, fare in (("fast", 1, 4), ("slow", 3, 2)):
        for departure in snapshot.departures:
            delay = departure - arrival
            if delay == 0:
                yield Plan(fare, departure + 1, route)
            elif delay > 0 and snapshot.wait is not None:
                yield Plan(fare + delay * snapshot.wait, departure + 1, route)
    if snapshot.direct is not None:
        yield Plan(snapshot.direct, 4, "direct")


def cheapest(options):
    return min(options, key=lambda p: (p.cost, p.arrival), default=None)


def reference(snapshot):
    return cheapest(journeys(snapshot))


def check(ok, *context):
    if not ok:
        raise AssertionError(context)


def study(snapshot, counts):
    trips = tuple(journeys(snapshot))
    expected = reference(snapshot)
    counts["maps"] += 1
    counts["trips"] += len(trips)
    counts[expected.route if expected else "unreachable"] += 1
    counts["cost_ties"] += sum(p.cost == expected.cost for p in trips) > 1
    for policy, drop in (("cheap", "fast"), ("early", "slow")):
        choice = cheapest(p for p in trips if p.route != drop)
        wrong = choice != expected
        check(wrong == (expected is not None and expected.route == drop), policy, snapshot)
        counts[policy + "_wrong"] += wrong
        counts[policy + "_missed"] += wrong and choice is None

    # Independent checkpoints. The incumbent includes only processed departures.
    states = []
    for work in range(6):
        search = Search(snapshot)
        search.advance(work)
        incumbent = cheapest(p for p in trips if work and (p.route == "direct" or p.arrival <= work))
        check(search.work == work and search.best == incumbent, "incumbent", snapshot, work)
        frontier = {}
        if 1 <= work <= 3:
            frontier[3] = Plan(1, 3, "slow")
        if work == 1:
            frontier[1] = Plan(3, 1, "fast")
        if snapshot.wait is not None:
            if work == 2:
                frontier[2] = Plan(3 + snapshot.wait, 2, "fast")
            if work == 4:
                frontier[4] = Plan(1 + snapshot.wait, 4, "slow")
        check(search.frontier == frontier, "frontier", snapshot, work)
        check(search.result() == (expected if work == 5 else "pending"), "visibility", snapshot, work)
        states.append(vars(search))
        counts["peak"] = max(counts["peak"], len(search.frontier))
        if 0 < work < 5:
            counts["cuts"] += 1
            missing = deepcopy(search)
            missing.frontier.clear()
            missing.advance(5)
            counts["lost_frontier"] += missing.result() != expected
            missing = deepcopy(search)
            missing.best = None
            missing.advance(5)
            counts["lost_best"] += missing.result() != expected

    # Every partition of the five units. Pause and resume at each selected cut.
    for cuts in product((False, True), repeat=4):
        search = Search(snapshot)
        for end, stop in enumerate((True, *cuts, True)):
            if not stop:
                continue
            search.advance(end - search.work)
            search.advance(0)
            check(vars(search) == states[end] and search.result() == (expected if end == 5 else "pending"),
                  "slice", snapshot, cuts, end)
            search = deepcopy(search)
            counts["reads"] += 1
        search.advance(1)
        check(vars(search) == states[5] and search.result() == expected, "resume", snapshot, cuts)
        counts["schedules"] += 1


def run():
    # No two winners tie on both fare and time in this domain. Test rank separately.
    tied = tuple(Plan(4, 4, route) for route in ("fast", "slow", "direct"))
    for order in permutations(tied):
        check(tuple(sorted(order, key=rank)) == tied, "priority", order)
    check(reference(Map((2,), 0, 5)) == Plan(4, 3, "fast")
          and reference(Map((2,), 2, 5)) == reference(Map((2,), None, 5)) == Plan(5, 4, "direct")
          and reference(Map((3,), None, 5)) == Plan(2, 4, "slow")
          and reference(Map((2,), None, None)) is None, "examples")
    counts = Counter()
    for flags, wait, direct in product(product((False, True), repeat=4), (None, 0, 1, 2), (None, 4, 5, 6)):
        departures = tuple(t for t, present in enumerate(flags, 1) if present)
        study(Map(departures, wait, direct), counts)
    check(counts["maps"] == 256 and counts["cuts"] == 1024 and counts["peak"] == 2
          and counts["schedules"] == 4096 and counts["reads"] == 16384
          and min(counts[k] for k in ("cheap_missed", "early_missed", "lost_frontier",
                                      "lost_best", "direct", "unreachable", "cost_ties")) > 0, counts)
    print(" ".join(f"{key}={value}" for key, value in sorted(counts.items())))
    print("PASS")


if __name__ == "__main__":
    run()
