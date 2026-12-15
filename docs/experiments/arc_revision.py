"""Two observations of one attempt, docs/ARC_CONTACT_AND_REVISION.md §3."""
from collections import Counter
from fractions import Fraction as F
from itertools import permutations, product
from pathlib import Path
from runpy import run_path


HERE = Path(__file__).parent
solve = run_path(str(HERE / "arc_contact.py"))["solve"]
replay = run_path(str(HERE / "animation_replay.py"))
ORDERS = tuple(permutations((0, 1)))
TIMES = tuple(F(i, 8) for i in range(1, 5))


def check(ok, *context):
    if not ok:
        raise RuntimeError(context)


def reports(result, d, arc, command):
    # The contact prefix ends before applying the release command.
    touched = result.contact is not None and result.contact <= d
    return ((arc, None), touched), ((arc, command), result.blocked)


def read(archive, arc, command):
    evidence = archive.get((arc, None)), archive.get((arc, command))
    if False in evidence:
        return False
    return True if all(evidence) else None


def history(old, new, flip, prior_order, next_order, prior, revised):
    archive = {}
    sink = replay["CounterSink"]()
    # An already completed action, independent of the attempted ride.
    confirmed = replay["intervals"](0, (4,))[1]
    edits = []
    visible = False
    active = (0, 0)
    checks = 0

    def deliver(packet, expected, confirm=False):
        nonlocal visible, checks
        key, value = packet
        check(archive.setdefault(key, value) == value, "conflicting packet", packet)
        answer = read(archive, *active)
        check(answer is expected, packet, active, archive, answer, expected)
        if visible != (answer is True):
            visible = not visible
            edits.append("show" if visible else "remove")
        if confirm:
            sink.deliver(confirmed)
        check(sink.count == int(checks > 0), "confirmed history", checks, sink.count)
        checks += 1

    # A single true premise leaves the other unknown. A false one suffices.
    first, second = prior_order
    deliver(old[first], None if prior[first] else False)
    deliver(old[second], all(prior), confirm=True)
    active = (int(flip), 1)  # The first new report and the revision arrive together.
    for step, index in enumerate(next_order):
        expected = all(revised)
        if flip and step == 0:
            expected = None if revised[index] else False
        deliver(new[index], expected)
        for stale in old:
            deliver(stale, expected, confirm=True)
        deliver(new[index], expected)

    expected_edits = ["show"] if all(prior) else []
    if all(prior) != all(revised):
        expected_edits.append("show" if all(revised) else "remove")
    check(edits == expected_edits, prior, revised, edits, expected_edits)
    return checks


def main():
    first_wrong = {}
    for flip in (False, True):
        totals = Counter()
        orders = ORDERS if flip else ((1,),)
        for case in product((-1, 1), TIMES, (F(1, 8), F(1, 4)), TIMES):
            sign, h, c, d = case
            b = 1 / (h*h + (1-h)**2) - 1 + c*h
            updated = -sign if flip else sign
            old = reports(solve(sign, b, c, d, 0), d, 0, 0)
            new = reports(solve(updated, b, c, d, -5), d, int(flip), 1)
            # On this grid every upper arc with j=0 is blocked by step end,
            # including a free-flight hit when d<h. With j=-5 only h<d survives.
            prior = (sign > 0 and h <= d, sign > 0)
            revised = (updated > 0 and h <= d, updated > 0 and h < d)
            for pair, expected in ((old, prior), (new, revised)):
                check(tuple(value for _, value in pair) == expected, case, pair, expected)
            for before, after in product(ORDERS, orders):
                totals["histories"] += 1
                totals["reads"] += history(old, new, flip, before, after, prior, revised)
            totals["predicted"] += all(prior)
            totals["retained"] += all(prior) and all(revised)
            totals["withdrawn"] += all(prior) and not all(revised)
            totals["added"] += not all(prior) and all(revised)
            controls = {"replace_second_only": old[0][1] and new[1][1],
                        "touch_is_block": new[0][1]}
            for name, answer in controls.items():
                if answer != all(revised):
                    totals[name] += 1
                    first_wrong.setdefault(name, (flip, case, answer, all(revised)))

        expected = (256, 2560, 20, 0, 20, 12, 12, 8) if flip else (128, 768, 20, 12, 8, 0, 0, 8)
        fields = ("histories", "reads", "predicted", "retained", "withdrawn", "added",
                  "replace_second_only", "touch_is_block")
        check(tuple(totals[k] for k in fields) == expected, flip, totals)
        print("flip", flip, "cases 64", {k: totals[k] for k in fields})
    for name, witness in first_wrong.items():
        print(name, "first(flip,(sign,h,c,d),answer,expected)", witness)
    print("PASS")


if __name__ == "__main__":
    main()
