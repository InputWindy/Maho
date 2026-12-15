"""Three measured intervals, one feasible history. docs/JOINT_HISTORY_AND_RETRY.md §1."""
from collections import Counter
from fractions import Fraction as F
from functools import cache
from itertools import product
from pathlib import Path
from runpy import run_path

prior = run_path(str(Path(__file__).with_name("support_bounds.py")))
check, TIMES, SITES = prior["check"], prior["TIMES"], prior["SITES"]
measured = cache(prior["bounds"])
PATTERNS = tuple(product((0, 1), repeat=3))
EMPTY, SPLIT, FULL = (0, 0, 0), (1, 0, 1), (1, 1, 1)


def corners(rows, total):
    """Box intersected with a closed slab. At most one coordinate can be free."""
    box = [(max(0, lo), min(hi, 2-abs(m))) for m, lo, hi in rows]
    low, high = total
    if low > high or any(a > b for a, b in box):
        return ()
    points = {p for p in product(*box) if low <= sum(p) <= high}
    for i in TIMES:
        j, k = (n for n in TIMES if n != i)
        a, b = box[i]
        for target, left, right in product(total, box[j], box[k]):
            t = target - left - right
            if a <= t <= b:
                row = [None] * 3
                row[i], row[j], row[k] = t, left, right
                points.add(tuple(row))
    return sorted(points)


def reactions(rows, point):
    return tuple((F(2-m-t, 2), t, F(2+m-t, 2)) for (m, _, _), t in zip(rows, point))


def histories(rows, total):
    if len(rows) != len(TIMES):
        raise ValueError("incomplete history")
    points = corners(rows, total)
    if not points:
        return ()
    loads = [reactions(rows, point) for point in points]
    result = []
    for site in SITES:
        values = [tuple(row[site] for row in history) for history in loads]
        limits = tuple((min(col), max(col)) for col in zip(*values))
        witnesses = {}
        for pattern in PATTERNS:
            # The requested zeros select a face. Its vertex average preserves
            # every strict positive attainable anywhere on the face.
            face = [p for p, forces in zip(points, values)
                    if all(bit or force == 0 for bit, force in zip(pattern, forces))]
            if face:
                center = tuple(F(sum(col), len(face)) for col in zip(*face))
                history = reactions(rows, center)
                if all(row[site] > 0 for bit, row in zip(pattern, history) if bit):
                    witnesses[pattern] = history
        result.append((limits, witnesses))
    return tuple(result)


def independent(box, total, site, pattern):
    """Add restricted intervals, keeping track of open endpoints."""
    if not box:
        return False
    lower = upper = 0
    lower_open = upper_open = False
    for (a, b, zeros), positive in zip(box, pattern):
        z = zeros[site]
        if not positive:
            if z is None or not a <= z <= b:
                return False
            a = b = z
        elif a == b == z:
            return False
        elif a == z:
            lower_open = True
        elif b == z:
            upper_open = True
        lower += a
        upper += b
    lo, hi = total
    return (lo <= hi and (lower < hi or (lower == hi and not lower_open))
            and (upper > lo or (upper == lo and not upper_open)))


def reference_box(rows):
    # Use the previous single-segment point/pair construction. For a site,
    # zero is attainable only at an endpoint of its equilibrium segment.
    box = []
    for m, lo, hi in rows:
        vertices = prior["vertices"]((0, 0, 0), m)
        if not vertices:
            return ()
        a = max(lo, min(p[1] for p in vertices))
        b = min(hi, max(p[1] for p in vertices))
        if a > b:
            return ()
        zeros = tuple(next((p[1] for p in vertices if p[i] == 0), None) for i in SITES)
        box.append((a, b, zeros))
    return box


def projection(box, total):
    low, high = total
    lower = sum(a for a, _, _ in box)
    upper = sum(b for _, b, _ in box)
    if not box or low > high or lower > high or upper < low:
        return ()
    return tuple((max(a, low-(upper-b)), min(b, high-(lower-a))) for a, b, _ in box)


def validate(rows, total, site, pattern, history):
    check(len(history) == len(rows), history)
    for (m, lo, hi), bit, forces in zip(rows, pattern, history):
        l, t, r = forces
        check(min(forces) >= 0 and sum(forces) == 2 and r-l == m and lo <= t <= hi
              and (forces[site] > 0) == bit, rows, total, site, pattern, history)
    check(total[0] <= sum(row[1] for row in history) <= total[1], total, history)


def combine(limits):
    signs = [{int(lo > 0), int(hi > 0)} for lo, hi in limits]
    return set(product(*signs))


def inspect_case(rows, total, box, loose, counts):
    exact = histories(rows, total)
    projected = projection(box, total)
    check(bool(exact) == bool(projected), rows, total, exact, projected)
    if not exact:
        check(not any(independent(box, total, i, p) for i in SITES for p in PATTERNS),
              rows, total)
        counts["impossible"] += 1
        return
    counts["feasible"] += 1
    check(len(exact) == len(SITES), rows, total)
    for site, (limits, witnesses) in enumerate(exact):
        expected = {p for p in PATTERNS if independent(box, total, site, p)}
        patterns = set(witnesses)
        check(patterns == expected and patterns, rows, total, site, patterns, expected)
        for p, history in witnesses.items():
            validate(rows, total, site, p, history)
        for (a, b), (m, _, _), span in zip(projected, rows, limits):
            # Equilibrium at each projected endpoint, via the earlier point/pair solver.
            state = (0, 0, 0), m
            ends = tuple(measured(state, t)[site][0] for t in (a, b))
            check(span == (min(ends), max(ends)), rows, total, site, span, ends)

        packed = combine(limits)
        check(patterns <= packed <= loose[site], rows, total, site)
        check((FULL in packed) == (FULL in patterns), rows, total, site)
        counts["witnesses"] += len(patterns)
        counts["unique" if len(patterns) == 1 else "uncertain"] += 1
        counts["loose_extra"] += len(loose[site] - patterns)
        counts["packed_extra"] += len(packed - patterns)
        counts["packed_wrong_sites"] += packed != patterns
        counts["must_ever"] += EMPTY not in patterns
        counts["may_always"] += FULL in patterns
        counts["may_split"] += SPLIT in patterns
        counts["both"] += FULL in patterns and SPLIT in patterns
        counts["false_empty"] += EMPTY in packed - patterns
        counts["false_split"] += SPLIT in packed - patterns
        counts["false_single"] += sum(sum(p) == 1 for p in packed - patterns)


def revisions():
    # Rebuild the entire three-interval inference on each measurement change.
    rows = ((0, 0, 1),) * 3
    original = histories(rows, (0, 3))
    unit = histories(rows, (1, 1))
    double = histories(rows, (2, 2))
    for result, minimum in ((original, 0), (unit, 1), (double, 2)):
        check(result[1][0] == ((0, 1),)*3, result)
        check(set(result[1][1]) == {p for p in PATTERNS if sum(p) >= minimum}, result)
    check(tuple(row[1] for row in unit[1][1][FULL]) == (F(1, 3),)*3, unit)
    for p in (SPLIT, FULL):
        report = prior["local"]["Report"](prior["SCOPE"], 1, "M", tuple(
            (i, 0, row[1]) for i, row in enumerate(unit[1][1][p])))
        first, _, last = prior["local"]["recover"](report)
        check(first.contact == last.contact == 1 and first.load == 1
              and last.load == (2 if p == SPLIT else 1), p, report)
    check(histories(rows, (0, 3)) == original)
    # End supports change in the opposite direction. No tolerance at zero.
    epsilon = F(1, 10**12)
    exact = histories(((0, 0, 2),)*3, (6-epsilon, 6-epsilon))
    for i in (0, 2):
        check(set(exact[i][1]) == set(PATTERNS)-{EMPTY}, i, exact)
    fixed = histories(((-2, 0, 2), (2, 0, 2), (-2, 0, 2)), (0, 0))
    check(set(fixed[0][1]) == {SPLIT} and set(fixed[1][1]) == {EMPTY}
          and set(fixed[2][1]) == {(0, 1, 0)}, fixed)
    # At fixed sum, narrowing the first reading changes both untouched segments.
    narrowed = ((0, 1, 1),) + rows[1:]
    check(histories(narrowed, (1, 1))[1][0] == ((1, 1), (0, 0), (0, 0)))
    check(not histories(narrowed, (0, F(1, 2))))
    check(not histories(rows, (2, 1)))
    for bad in ((0, 1, 0), (3, 0, 1), (-1, F(3, 2), 2), (0, -1, -1)):
        invalid = (bad,) + rows[1:]
        check(not histories(invalid, (0, 3)), bad)
        box = reference_box(invalid)
        check(not box and not any(independent(box, (0, 3), i, p)
                                  for i in SITES for p in PATTERNS), bad)
    signed = ((0, -1, 1),)*3
    check(histories(signed, (-1, 3)) == original)
    box = reference_box(signed)
    check(projection(box, (-1, 3)) == ((0, 1),)*3)
    for site in SITES:
        check(set(original[site][1]) == {p for p in PATTERNS
                                        if independent(box, (-1, 3), site, p)}, site)
    try:
        histories(rows[:2], (0, 1))
    except ValueError:
        pass
    else:
        raise RuntimeError("partial coverage accepted")


def main():
    revisions()
    states = ((0, 0, 1), (0, 0, 2), (-1, 0, 2), (1, 0, 2),
              (0, F(1, 2), F(3, 2)), (0, 1, 1), (0, 0, 0))
    totals = ((0, 6), (0, 0), (1, 1), (2, 2), (3, 3), (6, 6),
              (F(1, 2), F(3, 2)), (2, 5))
    counts = Counter()
    for rows in product(states, repeat=3):
        box = reference_box(rows)
        loose = [combine(limits) for limits, _ in histories(rows, (0, 6))]
        for total in totals:
            inspect_case(rows, total, box, loose, counts)
    check(counts == {
        "feasible": 1980, "impossible": 764, "unique": 3039, "uncertain": 2901,
        "witnesses": 12166, "loose_extra": 5062, "packed_extra": 1181,
        "packed_wrong_sites": 803, "must_ever": 5656, "may_always": 4868,
        "may_split": 1686, "both": 1430, "false_empty": 404, "false_single": 777,
        "false_split": 0,
    }, counts)
    print("inputs", len(states)**3 * len(totals), dict(sorted(counts.items())))
    print("PASS")


if __name__ == "__main__":
    main()
