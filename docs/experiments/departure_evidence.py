"""Joint check for docs/CONTACT_SCOPE_AND_DEPARTURE.md. No engine input."""
from collections import Counter
from itertools import product
from math import pi
from pathlib import Path
from runpy import run_path


def check(ok, *context):
    if not ok:
        raise RuntimeError(context)


def main():
    here = Path(__file__).parent
    infer = run_path(str(here / "contact_scope.py"))["infer"]
    motion = run_path(str(here / "rotating_departure.py"))
    reports = run_path(str(here / "late_reports.py"))

    # Translate the release point to station 1. Translation leaves velocity
    # unchanged. The obstruction in the measured direction is a given observation.
    sweeps = {}
    for foot, turn in product((1, -1), (-1, 1)):
        case = motion["Case"](turn, "uniform", foot, 0, 0, 0, True)
        velocity = motion["depart"](case, turn * pi / 2).velocity
        check(velocity == -foot * pi / 2, case, velocity)
        sweeps[foot, turn] = 2 if velocity.real > 0 else 0

    def decide(end, evidence):
        if evidence is None:
            return "unknown"
        check(evidence is True, "expected a measured obstruction", evidence)
        return infer((1, end, 1, False, 0), (1, 2, 1, True))

    counts = Counter()
    for history in reports["cases"]():
        frames = reports["simulate"](history)
        check(len(frames) == 5 and frames[0].geometry is None, history)
        final = frames[-1]
        for (foot, turn), end in sweeps.items():
            expected = "fail" if foot < 0 and "obstacle" not in history.changes else "unknown"
            answer = decide(end, final.geometry)
            check(answer == expected, history, foot, turn, answer, expected)
            counts[answer] += 1

            action_only = decide(end, final.action)
            ignore_direction = decide(2, final.geometry)
            counts["action_retained"] += action_only == "fail"
            counts["action_missed"] += action_only != expected
            counts["wrong_direction"] += ignore_direction != expected
            still_current = all(c in ("keep", "unrelated") for c in history.changes)
            check(action_only == ("fail" if foot < 0 and still_current else "unknown"),
                  history, foot, turn, action_only)
            check(ignore_direction == ("unknown" if "obstacle" in history.changes else "fail"),
                  history, foot, turn, ignore_direction)
    check(counts == {"fail": 10368, "unknown": 28048, "action_retained": 128,
                     "action_missed": 10240, "wrong_direction": 10368}, counts)
    print("cases", counts["fail"] + counts["unknown"], "fail", counts["fail"], "unknown", counts["unknown"])
    print("action_retained", counts["action_retained"], "action_missed", counts["action_missed"],
          "wrong_direction", counts["wrong_direction"])
    print("PASS")


if __name__ == "__main__":
    main()
