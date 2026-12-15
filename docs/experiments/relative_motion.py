"""Exact first-contact comparison for docs/RELATIVE_MOTION_EXPERIMENT.md."""
from collections import Counter
from fractions import Fraction
from itertools import product

LIMIT = 6
WIDTH = 2 * LIMIT
TIMES = sorted({Fraction(k, n) for n in range(1, WIDTH + 1) for k in range(n + 1)})


def require(condition, detail):
    if not condition:
        raise RuntimeError(detail)


def first_overlap(g, a, b):
    # Intersect two world-space intervals at all possible endpoint crossings.
    for time in TIMES:
        k, n = time.as_integer_ratio()
        left_start, left_end = -WIDTH * n + a * k, a * k
        right_start, right_end = g * n + b * k, (g + WIDTH) * n + b * k
        if max(left_start, right_start) <= min(left_end, right_end):
            return time
    return None


def sweep(g, closing):
    return Fraction(g, closing) if closing >= g else None


def classify(reference, result):
    if reference == result:
        return "exact"
    if result is None:
        return "miss"
    if reference is None:
        return "false"
    return "early" if result < reference else "late"


def group(a, b):
    if not a or not b:
        return "stationary"
    if a * b > 0:
        return "same"
    return "inward" if a > 0 else "outward"


def main():
    require(first_overlap(3, 2, -2) == Fraction(3, 4) and sweep(3, 2) is None, "miss example")
    require(first_overlap(3, 4, 4) is None and sweep(3, 4) == Fraction(3, 4), "false example")
    require(first_overlap(3, 4, 0) == Fraction(3, 4), "common translation")
    # On the last of N equal substeps the gap is 4/N and each side moves only 2/N.
    for n in (1, 2, 4, 8, 16, 32, 64):
        require(all(sweep(4 * (n - i), 2) is None for i in range(n)), n)
    require(first_overlap(4, 2, -2) == 1, "endpoint")
    expected = {"stationary": set(), "inward": {"miss", "late"},
                "outward": set(), "same": {"false", "early"}}
    scores = {key: Counter() for key in ("freeze_B", "freeze_A", "earliest", "relative", *expected)}
    worst = {}
    motions = range(-LIMIT, LIMIT + 1)
    for g, a, b in product(range(1, LIMIT + 1), motions, motions):
        truth = first_overlap(g, a, b)
        pair = sweep(g, max(a, -b))
        motion = group(a, b)
        candidates = {"freeze_B": sweep(g, a), "freeze_A": sweep(g, -b),
                      "earliest": pair, "relative": sweep(g, a - b), motion: pair}
        for label, result in candidates.items():
            scores[label][classify(truth, result)] += 1
        case = (g, a, b)
        require(candidates["relative"] == truth, case)
        require(pair == min((x for x in (sweep(g, a), sweep(g, -b)) if x is not None),
                            default=None), case)
        error = classify(truth, pair)
        require(error == "exact" or error in expected[motion], case)
        if error != "exact":
            # Spatial errors in grid units, temporal errors in step fractions.
            if error == "miss":
                magnitude = a - b - g
            elif error == "false":
                magnitude = g + (b - a) * pair
            else:
                magnitude = abs(pair - truth)
            if error not in worst or magnitude > worst[error][0]:
                worst[error] = (magnitude, case, truth, pair)
    total = LIMIT * (2 * LIMIT + 1) ** 2
    require(sum(scores["relative"].values()) == total, "incomplete grid")
    require(set(worst) == {"miss", "false", "early", "late"}, "error coverage")
    fields = ("exact", "miss", "false", "early", "late")
    # Count the integer grid by gap g=1..6, independently of the time oracle.
    # Inward misses form a triangle g*(g-1)/2. Late hits are 36-(g-1)**2.
    # Same-direction early hits form two triangles (7-g)*(6-g) in total.
    # Of 12*(7-g) same-direction frozen hits, all remaining hits are false.
    # The other 1014-35-161-70-182 cases are exact.
    measured = tuple(scores["earliest"][field] for field in fields)
    require(measured == (566, 35, 182, 70, 161), ("earliest counts", measured))
    print("method/group", "cases", *fields)
    for label, counts in scores.items():
        print(label, sum(counts.values()), *(counts[key] for key in fields))
    for label, (size, case, truth, pair) in sorted(worst.items()):
        print(label, "maximum", size, "at", case, "reference", truth, "earliest", pair)


if __name__ == "__main__":
    main()
