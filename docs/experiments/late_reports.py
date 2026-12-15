"""Late report study from docs/CONTACT_SCOPE_AND_DEPARTURE.md. Python 3.10+."""
from collections import Counter
from itertools import permutations, product
from typing import NamedTuple


CHANGES = ("keep", "platform", "reboard", "actor", "reissue", "obstacle", "unrelated")


class Case(NamedTuple):
    changes: tuple
    due: int


class Context(NamedTuple):
    # Pairs contain a reusable display number and a distinct occurrence.
    actor: tuple = (1, 0)
    authority: int = 0
    request: tuple = (3, 0)
    ride: int = 0
    platform: tuple = (7, 0)
    obstacle: tuple = (4, 0)


class Report(NamedTuple):
    sample: int
    source: Context
    blocked: bool
    insufficient_clearance: bool | None  # independent survey of a fixed segment
    revision: int = 1

    @property
    def key(self):
        # One result per attempt and sample in this window.
        return self.sample, self.source, self.revision


class Frame(NamedTuple):
    history: tuple  # accepted reports, including their original ownership
    action: bool | None
    geometry: bool | None


ORIGINAL = Report(1, Context(), True, True)


def check(ok, *context):
    if not ok:
        raise RuntimeError(context)


def cases():
    for changes in product(CHANGES, repeat=4):
        for due in range(2, 6):
            yield Case(changes, due)


def reference(case):
    """Inspect all intervening boundaries, independent of the identity representation."""
    trace = []
    for step in range(1, 6):
        if step < case.due:
            trace.append(Frame((), None, None))
        else:
            past = case.changes[:step - 1]
            action = True if all(c in ("keep", "unrelated") for c in past) else None
            geometry = None if "obstacle" in past else True
            trace.append(Frame((ORIGINAL,), action, geometry))
    return tuple(trace)


def transition(ctx, change, step):
    # Each changed dependency gets a fresh occurrence even on a second replacement.
    if change == "platform":
        return ctx._replace(platform=(ctx.platform[0], step), ride=step)
    if change == "reboard":
        return ctx._replace(ride=step)
    if change == "actor":
        return ctx._replace(actor=(ctx.actor[0], step))
    if change == "reissue":
        return ctx._replace(authority=step, request=(ctx.request[0], step))
    if change == "obstacle":
        return ctx._replace(obstacle=(ctx.obstacle[0], step))
    check(change in ("keep", "unrelated"), change)
    return ctx


def receive(archive, batch, confirmed):
    """Trusted history maps an occurrence to its accepted fact or an explicit withdrawal."""
    if any(e.key not in confirmed for e in batch):
        return "missing_source"
    if any(confirmed[e.key] not in (None, e) for e in batch):
        return "conflict"
    for e in batch:
        if confirmed[e.key] is not None:
            archive.setdefault(e.key, e)
    return "accepted"


def read(archive, ctx, *, may_share=True):
    # The decision is made from eligible evidence, including on later cache reads.
    reports = tuple(sorted(archive.values(), key=lambda r: r.key))
    action = geometry = None
    for e in reports:
        if e.source == ctx:
            action = e.blocked
        if may_share and e.source.obstacle == ctx.obstacle and e.insufficient_clearance is not None:
            geometry = e.insufficient_clearance
    return Frame(reports, action, geometry)


def simulate(case):
    archive = {}
    ledger = {ORIGINAL.key: ORIGINAL}
    trace = []
    ctx = Context()
    for step in range(1, 6):
        if step > 1:
            ctx = transition(ctx, case.changes[step - 2], step)
        if step == case.due:
            check(receive(archive, (ORIGINAL,), ledger) == "accepted", case)
            check(receive(archive, (ORIGINAL,), ledger) == "accepted", "duplicate", case)
        trace.append(read(archive, ctx))
    return tuple(trace)


def controls(case, truth, counts, witnesses):
    ctx = Context()
    changed = False
    seen = set()
    for step, change in enumerate(case.changes, 2):
        ctx = transition(ctx, change, step)
        changed |= change != "keep"
        if step < case.due:
            continue
        if step == case.due:
            cached = truth[step - 1]
        source = ORIGINAL.source
        same_numbers = (ctx.actor[0], ctx.request[0], ctx.platform[0], ctx.obstacle[0]) == (
            source.actor[0], source.request[0], source.platform[0], source.obstacle[0])
        for policy, permitted in (("display", same_numbers),
                                  ("platform_only", ctx.platform == source.platform),
                                  ("invalidate_all", not changed),
                                  ("delivery_only", None)):
            for reader in ("action", "geometry"):
                control = getattr(cached, reader) if policy == "delivery_only" else (
                    True if permitted else None)
                wanted = getattr(truth[step - 1], reader)
                key = policy, reader
                if wanted != control and key not in seen:
                    counts[key] += 1
                    seen.add(key)
                    witnesses.setdefault(key, (case, step, wanted, control))


def ownership_examples():
    archive = {ORIGINAL.key: ORIGINAL}
    for field, value in ORIGINAL.source._asdict().items():
        changed = (value[0], value[1] + 1) if isinstance(value, tuple) else value + 1
        context = ORIGINAL.source._replace(**{field: changed})
        geometry = None if field == "obstacle" else True
        check(read(archive, context) == Frame((ORIGINAL,), None, geometry), "dependency", field)

    # One result per sample for this attempt. No same-step tie or independent survey.
    older = Report(1, Context(), True, None)
    newer = Report(2, Context(), False, None)
    ledger = {e.key: e for e in (older, newer)}
    for first, second in permutations((older, newer)):
        archive = {}
        check(receive(archive, (first,), ledger) == "accepted", first)
        check(read(archive, Context()) == Frame((first,), first.blocked, None), first)
        check(receive(archive, (second,), ledger) == "accepted", second)
        check(read(archive, Context()) == Frame((older, newer), False, None), "recency", first)
    print("isolated_dependencies", len(Context._fields), "sample_orders", 2)


def batch_examples():
    other = Report(2, Context(request=(3, 1)), False, None)
    ledger = {e.key: e for e in (ORIGINAL, other)}
    batches = sorted(set(permutations((ORIGINAL, other, ORIGINAL))))
    check(len(batches) == 3, batches)
    wrong = 0
    for batch in batches:
        archive = {}
        check(receive(archive, batch, ledger) == "accepted", batch)
        check(read(archive, Context()) == Frame((ORIGINAL, other), True, True), "delivery", batch)
        check(read(archive, other.source).action is False, "parallel request", batch)
        latest = max(batch, key=lambda e: e.sample)
        wrong += latest.source != Context()
    check(wrong == len(batches), "filter after selection")
    print("batch_orders", len(batches), "latest_before_filter_wrong", wrong)

    # Before irreversible confirmation the prediction can be withdrawn.
    corrected = ORIGINAL._replace(blocked=False, insufficient_clearance=None, revision=2)
    proof = {ORIGINAL.key: None, corrected.key: corrected}
    archive = {}
    check(receive(archive, (ORIGINAL,), proof) == "accepted" and not archive, "withdrawal")
    check(receive(archive, (corrected, other), proof) == "missing_source" and not archive,
          "partial archive")
    check(receive(archive, (corrected, ORIGINAL, corrected), proof) == "accepted", "retry")
    check(read(archive, Context()) == Frame((corrected,), False, None), "stale prediction")
    check(receive(archive, (corrected._replace(blocked=True),), proof) == "conflict"
          and tuple(archive.values()) == (corrected,), "contradiction")
    print("withdrawn=1 missing_source=1 conflict=1 corrected=1")


def transfers():
    # Consecutive handovers can convey the right to ride and knowledge independently.
    totals = Counter()
    for length in (2, 3, 4):
        chain = [Context()]
        for step in range(2, length + 2):
            chain.append(transition(chain[-1], "platform", step))
        links = tuple(zip(chain, chain[1:]))
        for permits in product((0, 1, 2, 3), repeat=length):
            ride = {chain[0]}
            know = {chain[0]}
            for (old, new), bits in zip(links, permits, strict=True):
                if old in ride and bits & 1:
                    ride.add(new)
                if old in know and bits & 2:
                    know.add(new)
            end = chain[-1]
            can_ride, informed = end in ride, end in know
            check(can_ride == all(p in (1, 3) for p in permits), "ride chain", permits)
            check(informed == all(p in (2, 3) for p in permits), "knowledge chain", permits)
            view = read({ORIGINAL.key: ORIGINAL}, end, may_share=informed)
            check(view.action is None and view.geometry is (True if informed else None),
                  "transferred evidence", permits, view)
            totals[can_ride, informed] += 1
    # Each chain has one all-both history and 2**length histories per right.
    check(totals == {(True, True): 3, (True, False): 25, (False, True): 25,
                     (False, False): 283}, totals)
    print("transfer_chains", sum(totals.values()), "by(ride,knowledge)", dict(totals))


def error_count(policy, reader):
    # Independent count of first disagreements. Each reader requires every intervening
    # boundary to belong to its allowed set. Once both have lost evidence they agree.
    a = 2 if reader == "action" else 6
    if policy == "delivery_only":
        return sum(a**d * 7**(4-d) - a**4 for d in range(1, 5))
    b, common = {"display": (7, a), "platform_only": (6, 2 if a == 2 else 5),
                 "invalidate_all": (1, 1)}[policy]
    total = 0
    for d in range(1, 5):
        # On delivery exactly one entire prefix qualifies.
        total += (a**d + b**d - 2 * common**d) * 7**(4-d)
        # Later, a common prefix qualifies until the first incompatible boundary.
        for k in range(d + 1, 5):
            total += common**(k-1) * (a + b - 2 * common) * 7**(4-k)
    return total


def run():
    ownership_examples()
    batch_examples()
    transfers()
    grid = tuple(cases())
    check(len(set(grid)) == len(grid) == 9604, "grid")
    counts, witnesses, usable = Counter(), {}, Counter()
    for case in grid:
        truth, actual = reference(case), simulate(case)
        for step, (wanted, observed) in enumerate(zip(truth, actual, strict=True), 1):
            check(observed == wanted, case, step, wanted, observed)
            usable[step, "history"] += len(observed.history)
            usable[step, "action"] += observed.action is True
            usable[step, "geometry"] += observed.geometry is True
        controls(case, truth, counts, witnesses)

    print("cases", len(grid), "step history action geometry")
    for step in range(1, 6):
        values = tuple(usable[step, reader] for reader in ("history", "action", "geometry"))
        # Choose a delivery, an eligible prefix and an arbitrary suffix.
        check(values == tuple((step - 1) * k ** (step - 1) * 7 ** (5 - step) for k in (7, 2, 6)),
              step, values)
        print(step, *values)
    for policy in ("display", "platform_only", "invalidate_all", "delivery_only"):
        for reader in ("action", "geometry"):
            key = policy, reader
            check(counts[key] == error_count(policy, reader) > 0, "control", key, counts[key])
            print(*key, "cases", counts[key], "first(case,step,expected,control)", witnesses[key])
    print("PASS")


if __name__ == "__main__":
    run()
