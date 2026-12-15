"""Platform provenance and feedback replay, PLATFORM_SUPPORT_AND_FEEDBACK.md §4 (Python 3.10+)."""
from collections import Counter
from pathlib import Path
from runpy import run_path
from typing import NamedTuple

HERE = Path(__file__).resolve().parent
motion = run_path(str(HERE / "support_feedback.py"))
cases, reference, simulate, advance = (motion[k] for k in ("cases", "reference", "simulate", "advance"))
effects = run_path(str(HERE / "animation_replay.py"))
View, CounterSink, verify_view = (effects[k] for k in ("View", "CounterSink", "verify_view"))


def check(ok, *context):
    if not ok:
        raise RuntimeError(context)


class Sample(NamedTuple):
    platform: int
    lifetime: int
    revision: int
    step: int
    base: int


# Trusted schedule, independent of the sample buffer. A transfer specifies the
# boundary step, world position, departing identity and arriving identity.
START = (7, 1, 2)
TRANSFER = (1, 2, (7, 1), (7, 2))
PLANS = {
    "whole": ((START,) * 4, None),
    "revision": ((START,) + ((7, 1, 3),) * 3, None),
    "lifetime": ((START,) + ((7, 2, 2),) * 3, TRANSFER),
}


def packet(case, plan):
    return {step: Sample(7, 1 + (plan == "lifetime" and step > 1),
                         2 + (plan == "revision" and step > 1), step, x)
            for step, x in enumerate((2, case.p, 3, 1), 1)}


def validate(sources, transfer, rows, checkpoint):
    for step, source in enumerate(sources, 1):
        if step not in rows:
            return "missing", step
        row = rows[step]
        for field, value in zip(Sample._fields[:4], (*source, step)):
            if getattr(row, field) != value:
                return field, step
    if sources[0] != START or rows[1].base != checkpoint.base:
        return "anchor", 1
    previous, current = sources[0][:2], sources[1][:2]
    if previous != current and transfer != (1, checkpoint.base, previous, current):
        return "handover", 2
    return None


def marks(frames):
    return tuple(m for f in frames for m in f.marks)


def riders(frame, identity):
    return (identity if frame.attached else None, identity)


class Client:
    def __init__(self, prediction):
        self.frames = prediction
        self.bindings = tuple(riders(f, START[:2]) for f in prediction)
        self.view = View()
        self.view.revise(marks(prediction))
        self.sink = CounterSink()
        self.cursor = 1
        self.work = self.publications = self.edits = 0

    def snapshot(self):
        return (self.frames, self.bindings, self.cursor, self.work, self.publications,
                self.view.serial, self.view.visible.copy(), self.sink.count, self.sink.processed.copy())

    def correct(self, case, sources, transfer, rows):
        if self.cursor == 4:
            return "duplicate"
        checkpoint = self.frames[0]
        error = validate(sources, transfer, rows, checkpoint)
        if error:
            return error
        frames = [checkpoint]
        bindings = [self.bindings[0]]
        for step in range(2, 5):
            # Preserve the actual relative offset at the in-place transfer.
            identity = sources[step - 1][:2]
            active = tuple(identity if b is not None else None for b in bindings[-1])
            prev = frames[-1]._replace(attached=active[0] == identity)
            self.work += 1
            frames.append(advance(case, step, prev, rows[step].base))
            bindings.append(riders(frames[-1], identity))
        self.frames, self.bindings = tuple(frames), tuple(bindings)
        self.cursor = 4
        self.publications += 1
        confirmed = marks(frames)
        self.edits = self.view.revise(confirmed)
        self.sink.deliver(confirmed)
        return "accepted"


def corruptions(rows, transfer, guess):
    yield None, None, rows, transfer  # clean control
    for step, row in rows.items():
        yield "missing", step, {s: r for s, r in rows.items() if s != step}, transfer
        for field in Sample._fields[:4]:
            value = getattr(row, field)
            wrong = 3 - value if field == "lifetime" else value + 1
            yield field, step, {**rows, step: row._replace(**{field: wrong})}, transfer
    old = rows[2]._replace(base=guess, revision=rows[2].revision - 1)
    yield "old_trajectory", 2, {**rows, 2: old}, transfer
    if transfer:
        yield "handover", 2, rows, None


def feedback_controls(case, prediction, truth, counts, witnesses):
    for name in ("lost_pending", "stale_feedback"):
        prev = prediction[0]
        seen = set()
        if name == "lost_pending":
            prev = prev._replace(pending=())
        for step, wanted in enumerate(truth[1:], 2):
            actual = advance(case, step, prev, wanted.base)
            for field in ("memory", "owner"):
                left, right = getattr(wanted, field), getattr(actual, field)
                if field not in seen and left != right:
                    seen.add(field)
                    key = f"{name}.{field}"
                    counts[key] += 1
                    counts[f"{key}.{step}"] += 1
                    witnesses.setdefault(key, (case, step, left, right))
            prev = (actual._replace(pending=prediction[step - 1].pending)
                    if name == "stale_feedback" else actual)


def check_anchor():
    # Valid labels do not repair a mismatched position at the trusted boundary.
    case = motion["Case"](1, 1, False, 1, (1, 1, 1))
    client = Client(simulate(case._replace(p=3)))
    before = client.snapshot()
    rows = packet(case, "whole")
    rows[1] = rows[1]._replace(base=1)
    check(client.correct(case, *PLANS["whole"], rows) == ("anchor", 1)
          and client.snapshot() == before, "incompatible checkpoint")


def run():
    check_anchor()
    pairs = equal_final = different_marks = 0
    witness_pair = None
    totals, rejected, controls, first = Counter(), Counter(), Counter(), {}
    for case in cases():
        totals["cases"] += 1
        truth = reference(case)
        guess = case._replace(p=4 - case.p)
        prediction = simulate(guess)
        check(prediction == reference(guess) and prediction[0] == truth[0], "prediction", case)
        feedback_controls(case, prediction, truth, controls, first)
        expected = marks(truth)
        if case.p == 1:  # Compare each pair once, before multiplying by provenance plans.
            pairs += 1
            if truth[-1] == prediction[-1]:
                equal_final += 1
                predicted = marks(prediction)
                if expected != predicted:
                    different_marks += 1
                    if witness_pair is None:
                        witness_pair = (case, expected, predicted)
        for plan, (sources, transfer) in PLANS.items():
            rows = packet(case, plan)
            totals["plans"] += 1
            if any(row[:3] != rows[4][:3] for row in rows.values()):
                controls["last_only"] += 1
                first.setdefault("last_only", (plan, 1, rows[1][:3], rows[4][:3]))
            if transfer:
                totals["rebound" if truth[0].attached else "detached"] += 1
            identities = ((7, 1),) + ((7, 2) if plan == "lifetime" else (7, 1),) * 3
            wanted_bindings = tuple((base if f.attached else None, base)
                                    for f, base in zip(truth, identities, strict=True))
            for name, step, bad, proof in corruptions(rows, transfer, guess.p):
                client = Client(prediction)
                if name:
                    before = client.snapshot()
                    result = client.correct(case, sources, proof, bad)
                    reason = "revision" if name == "old_trajectory" else name
                    check(result == (reason, step) and client.snapshot() == before,
                          case, plan, name, step, result)
                    rejected[name] += 1
                prior = client.view.visible.copy()
                old_events = {k: m for k, (_, m) in prior.items()}
                check(client.correct(case, sources, transfer, rows) == "accepted"
                      and client.frames == truth and client.bindings == wanted_bindings
                      and (client.cursor, client.work, client.publications) == (4, 3, 1),
                      case, plan, name, "retry")
                verify_view(client.view, old_events, expected, client.edits, (case, plan))
                visible = client.view.visible
                check(tuple(client.sink.processed.values()) == expected and client.sink.count == len(expected)
                      and len({serial for serial, _ in visible.values()}) == len(visible)
                      and all(prior[k][0] == visible[k][0] for k in prior.keys() & visible.keys()),
                      case, plan, "effects")
                totals["retries" if name else "clean"] += 1
                totals["retry_marks" if name else "clean_marks"] += client.sink.count
                after = client.snapshot()
                check(client.correct(case, sources, transfer, rows) == "duplicate", case, plan)
                client.sink.deliver(expected)
                check(after == client.snapshot(), case, plan, "duplicate")
                totals["duplicates"] += 1
                totals["replayed"] += client.work
    check(totals["cases"] == 1296 and totals["plans"] == totals["clean"] == 3888
          and (totals["rebound"], totals["detached"]) == (1080, 216),
          "coverage", totals)
    check(all(rejected[k] == 15552 for k in ("missing", "platform", "lifetime", "revision", "step"))
          and rejected["old_trajectory"] == 3888 and rejected["handover"] == 1296
          and rejected.total() == totals["retries"] == 82944, "fault coverage", rejected)
    check(totals["duplicates"] == totals["clean"] + totals["retries"]
          and totals["replayed"] == totals["duplicates"] * 3, "delivery", totals)
    check(controls["last_only"] == 2592
          and (controls["lost_pending.memory"], controls["lost_pending.owner"]) == (816, 204)
          and (controls["stale_feedback.memory"], controls["stale_feedback.owner"]) == (436, 420)
          and (controls["stale_feedback.owner.3"], controls["stale_feedback.owner.4"]) == (252, 168),
          "controls", controls)
    check((pairs, equal_final, different_marks) == (648, 270, 198),
          "terminal comparison", pairs, equal_final, different_marks)
    print(f"pairs={pairs} equal_final={equal_final} different_marks={different_marks}",
          "first(input,marks_p1,marks_p3)", witness_pair)
    print("anchor mismatch rejected separately")
    print(" ".join(f"{k}={v}" for k, v in totals.items()))
    print("rejected", rejected.total(), dict(rejected))
    for name, witness in first.items():
        histogram = {s: controls[f"{name}.{s}"] for s in range(2, 5)} if name != "last_only" else {1: controls[name]}
        print(name, controls[name], histogram, "first(input,step,expected,control)", witness)
    print("PASS")


if __name__ == "__main__":
    run()
