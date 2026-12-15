"""Single-report inference on the static line in docs/CONTACT_SCOPE_AND_DEPARTURE.md."""
from collections import Counter, defaultdict
from itertools import product


STATIONS = range(4)
ATTEMPTS = tuple((a, b, size, auto) for a, b, size, auto in
                 product(STATIONS, STATIONS, (1, 2), (False, True)) if a != b)


def check(ok, *context):
    if not ok:
        raise RuntimeError(context)


def infer(report, query):
    """(start, end, size, autonomous, completed) vs (start, end, size, autonomous)."""
    a, b, size, auto, done = report
    x, y, needed, walk = query
    if report[:4] not in ATTEMPTS or query not in ATTEMPTS or done not in range(abs(b - a) + 1):
        raise ValueError((report, query))

    same_direction = (a < b) == (x < y)
    result = "pass"
    # Edges are numbered by the lesser endpoint. Independent untested edges
    # can be open or closed. A later proven failure overrides earlier doubt.
    for edge in range(min(x, y), max(x, y)):
        if min(a, b) <= edge < max(a, b):
            offset = edge - a if a < b else a - 1 - edge
            if offset < done and needed <= size and (not walk or (auto and same_direction)):
                continue
            if offset == done and needed >= size and (not auto or (walk and same_direction)):
                return "fail"
        result = "unknown"
    return result


def travel(world, attempt):
    """Reference execution. Step to the next station only if this world allows it."""
    start, goal, size, auto = attempt
    here = start
    while here != goal:
        step = 1 if here < goal else -1
        clearance, right, left = world[min(here, here + step)]
        if clearance < size or (auto and not (right if step > 0 else left)):
            break
        here += step
    return abs(here - start)


def compatible_worlds():
    # Store actual experiences, without deriving any constraints from a report.
    groups = defaultdict(list)
    states = tuple(product(range(3), (False, True), (False, True)))
    for world in product(states, repeat=3):
        lengths = [travel(world, attempt) for attempt in ATTEMPTS]
        passed = {q for q, n in zip(ATTEMPTS, lengths) if n == abs(q[1] - q[0])}
        for attempt, n in zip(ATTEMPTS, lengths):
            groups[attempt + (n,)].append(passed)
    return groups


def controls(report, query):
    a, b, size, auto, done = report
    x, y, needed, walk = query
    completed = done == abs(b - a)
    copied = "pass" if completed else "fail"
    if completed:
        yield "any_success", "pass"
        if (a, size, auto) == (x, needed, walk) and (a < b < y or a > b > y):
            yield "extend_only", "pass"
    if auto and query == (b, a, size, True):
        yield "reverse_only", copied
    if (a, b, auto) == (x, y, walk) and size != needed:
        yield "size_only", copied
    if auto and not completed and query == (a, b, size, False):
        yield "failure_implies_geometry", "fail"


def main():
    groups = compatible_worlds()
    check(len(ATTEMPTS) == 48 and len(groups) == 128, len(ATTEMPTS), len(groups))
    for attempt in ATTEMPTS:
        counts = [len(groups.get(attempt + (n,), ())) for n in range(abs(attempt[1] - attempt[0]) + 1)]
        check(min(counts) > 0 and sum(counts) == 1728, attempt, counts)

    totals, trials, errors = Counter(), Counter(), Counter()
    first = {}
    for report, worlds in sorted(groups.items()):
        always = set.intersection(*worlds)
        possible = set.union(*worlds)
        for q in ATTEMPTS:
            expected = "pass" if q in always else "unknown" if q in possible else "fail"
            answer = infer(report, q)
            check(answer == expected, report, q, answer, expected)
            totals[answer] += 1
            for name, prediction in controls(report, q):
                trials[name] += 1
                if prediction != expected:
                    errors[name] += 1
                    first.setdefault(name, (report, q, prediction, expected))
                    check(expected == "unknown", name, report, q)
                    if name == "size_only":
                        errors[prediction] += 1

    # For a completed prefix of length j, j*(j+1)/2 subpaths per direction.
    # For a failed edge, 6, 8, 6 oriented paths respectively contain that edge.
    certain_pass = (6 * 1 + 4 * 4 + 2 * 10) * (1 + 2) * (2 + 3)
    certain_fail = (6**2 + 8**2 + 6**2) * 3 * (4 + 1) // 2
    check(sum(totals.values()) == 6144 and totals["pass"] == certain_pass
          and totals["fail"] == certain_fail and totals["unknown"] == 4494, totals)
    expected_controls = {"any_success": (2304, 1854), "extend_only": (32, 32),
                         "reverse_only": (64, 64), "size_only": (128, 64),
                         "failure_implies_geometry": (40, 40)}
    check(set(first) == set(trials) == set(expected_controls), first, trials)
    check((errors["pass"], errors["fail"]) == (24, 40), errors)
    print("worlds 1728 attempts", len(ATTEMPTS), "reports", len(groups), "answers", sum(totals.values()))
    print("pass", totals["pass"], "fail", totals["fail"], "unknown", totals["unknown"])
    for name, counts in expected_controls.items():
        check((trials[name], errors[name]) == counts, name, trials, errors)
        print(name, "trials", trials[name], "wrong", errors[name], "first", *first[name])

    example = (0, 2, 2, True, 1)
    for query, expected in [((1, 0, 1, False), "pass"), ((1, 0, 1, True), "unknown"),
                            ((1, 2, 2, True), "fail"), ((1, 2, 2, False), "unknown"),
                            ((2, 3, 2, True), "unknown")]:
        check(infer(example, query) == expected, example, query, expected)
    print("PASS")


if __name__ == "__main__":
    main()
