"""Finite two-channel experiment described in docs/GAMEPLAY_HANDOFF_EXPERIMENT.md."""
from dataclasses import dataclass
from itertools import combinations, product


@dataclass(frozen=True, order=True)
class Action:
    name: str
    mask: int  # left=1, right=2
    deadline: int
    interruptible: bool = False
    cost: int = 0


@dataclass(frozen=True)
class Outcome:
    balance: int
    active: tuple
    next_due: int
    facts: tuple

    def state(self):
        return self.balance, self.active, self.next_due

    def by_request(self):
        # Stable grouping preserves the order within one request.
        return sorted(self.facts, key=lambda event: event[0])


def require(condition, detail):
    if not condition:
        raise RuntimeError(detail)


def initial_states():
    for masks in ((), (1,), (2,), (1, 2), (3,)):
        for flags in product((False, True), repeat=len(masks)):
            yield tuple(Action("LRH"[mask - 1], mask, 2 if mask == 2 else 1, flag)
                        for mask, flag in zip(masks, flags))


def reference(old, balance, requests):
    """Enumerate all permitted removal subsets. Keep only inclusion minima."""
    active = frozenset(old)
    facts = []
    for request in requests:
        actor = request.name
        if request.cost > balance:
            facts.append((actor, "unaffordable"))
            continue
        facts.append((actor, "start"))
        removable = [row for row in active if row.interruptible]
        feasible = []
        for count in range(len(removable) + 1):
            for rows in combinations(removable, count):
                removed = frozenset(rows)
                if all(not row.mask & request.mask for row in active - removed):
                    feasible.append(removed)
        if not feasible:
            facts.append((actor, "blocked"))
            continue
        minimal = [part for part in feasible if not any(other < part for other in feasible)]
        require(len(minimal) == 1, (active, request, minimal))
        victims = minimal[0]
        facts.extend((actor, "interrupt", row.name) for row in sorted(victims))
        balance -= request.cost
        active = (active - victims) | {request}
        facts.append((actor, "commit"))
    return Outcome(balance, tuple(sorted(active)), min((row.deadline for row in active), default=0),
                   tuple(facts))


def check_slots(slots):
    """Every live action must own exactly its declared hands, even between requests."""
    claimed = 0
    for owner in set(slots.values()):
        require(owner.mask in (1, 2, 3) and not (claimed & owner.mask), ("overlap", slots))
        claimed |= owner.mask
        actual = {hand for hand, row in slots.items() if row == owner}
        expected = {hand for hand in (1, 2) if hand & owner.mask}
        require(actual == expected, ("incomplete or stray ownership", owner, actual, expected))


def staged(old, balance, requests, capacity):
    """A private owner table and bounded fact buffer. A failed batch exposes no output."""
    slots = {hand: row for row in old for hand in (1, 2) if hand & row.mask}
    facts = []
    for request in requests:
        actor = request.name
        if balance < request.cost:
            batch = [(actor, "unaffordable")]
        else:
            batch = [(actor, "start")]
            conflicts = {slots[h] for h in (1, 2) if h & request.mask and h in slots}
            if any(not owner.interruptible for owner in conflicts):
                batch.append((actor, "blocked"))
            else:
                for owner in sorted(conflicts):
                    for hand in (1, 2):
                        if slots.get(hand) == owner:
                            del slots[hand]
                    batch.append((actor, "interrupt", owner.name))
                for hand in (1, 2):
                    if request.mask & hand:
                        slots[hand] = request
                balance -= request.cost
                batch.append((actor, "commit"))
        check_slots(slots)
        if len(batch) > capacity - len(facts):
            return None
        facts.extend(batch)
    active = tuple(sorted(set(slots.values())))
    due = min(row.deadline for row in slots.values()) if slots else 0
    return Outcome(balance, active, due, tuple(facts))


def examples():
    a = Action("A", 1, 3, cost=1)
    b = Action("B", 2, 4, cost=1)
    h = Action("H", 3, 1, True)
    for first, last in ((a, b), (b, a)):
        x, y = first.name, last.name
        require(reference((h,), 2, (first, last)) == Outcome(0, (a, b), 3, (
            (x, "start"), (x, "interrupt", "H"), (x, "commit"), (y, "start"), (y, "commit"))),
            "double ownership")
        require(reference((), 1, (first, last)) == Outcome(0, (first,), first.deadline, (
            (x, "start"), (x, "commit"), (y, "unaffordable"))), "shared balance")
        require(reference((), 2, (first, last)) == Outcome(0, (a, b), 3, (
            (x, "start"), (x, "commit"), (y, "start"), (y, "commit"))), "independent")
    left, right = Action("L", 1, 1, True), Action("R", 2, 2)
    both = Action("A", 3, 3, cost=2)
    require(reference((left, right), 2, (both, b)) == Outcome(2, (left, right), 1, (
        ("A", "start"), ("A", "blocked"), ("B", "start"), ("B", "blocked"))), "partial release")


def main():
    examples()
    states = tuple(initial_states())
    require(len(set(states)) == len(states) == 11, "initial states")
    offers = tuple(product((1, 2, 3), (1, 2)))
    counts = {group: [0, 0, 0, 0] for group in
              ("all", "intersect", "disjoint", "disjoint_shared_owner", "sufficient")}
    witnesses = {}
    for old, funds, (am, ac), (bm, bc) in product(states, range(5), offers, offers):
        a, b = Action("A", am, 3, cost=ac), Action("B", bm, 4, cost=bc)
        case = old, funds, a, b
        outcomes = []
        for requests in ((a, b), (b, a)):
            correct = reference(old, funds, requests)
            capacity = len(correct.facts)
            require(staged(old, funds, requests, capacity - 1) is None, ("capacity", case, requests))
            restored = staged(old, funds, requests, capacity)
            require(restored == correct, (case, requests, correct, restored))
            outcomes.append(restored)
        forward, reverse = outcomes
        if forward.state() != reverse.state():
            column = 1
        elif forward.by_request() != reverse.by_request():
            column = 2
        else:
            column = 3
        groups = ["all", "intersect" if am & bm else "disjoint"]
        if not am & bm:
            if any(row.mask & am and row.mask & bm for row in old):
                groups.append("disjoint_shared_owner")
            elif funds >= ac + bc:
                groups.append("sufficient")
                require(column == 3, ("sufficiency", case, forward, reverse))
        for group in groups:
            counts[group][0] += 1
            counts[group][column] += 1
            if column != 3:
                witnesses.setdefault((group, column), (case, forward, reverse))
    require(counts["all"][0] == 1980 and counts["sufficient"][0] > 0, "coverage")
    require(counts["disjoint_shared_owner"][2] > 0, "missing attribution witness")
    # Independent count by ownership and cost classes in docs/GAMEPLAY_HANDOFF_EXPERIMENT.md.
    expected = {
        "all": [1980, 557, 96, 1327],
        "intersect": [1540, 507, 40, 993],
        "disjoint": [440, 50, 56, 334],
        "disjoint_shared_owner": [80, 10, 16, 54],
        "sufficient": [144, 0, 0, 144],
    }
    require(counts == expected, ("group counts", counts, expected))
    print("group samples different_state same_state_different_facts both_equal")
    for group, values in counts.items():
        print(group, *values)
    for (group, column), (case, forward, reverse) in witnesses.items():
        if group != "all":
            print(group, "different_state" if column == 1 else "different_facts", case)
            print("  A-B", forward)
            print("  B-A", reverse)


if __name__ == "__main__":
    main()
