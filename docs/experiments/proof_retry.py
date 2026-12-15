"""Proof substitution and lost receipts. JOINT_HISTORY_AND_RETRY.md §1."""
from collections import Counter
from itertools import product
from pathlib import Path
from runpy import run_path
from typing import NamedTuple


base = run_path(str(Path(__file__).with_name("delayed_revocation.py")))
check, prior = base["check"], base["prior"]
A, B, C, D, old, renewed = (base[k] for k in ("A", "B", "C", "D", "old", "renewed"))
mixed = ((C,), (old, 1))
personal = ((D,), None)
pair, replacement = (((A, B), grant) for grant in (old, renewed))


class Key(NamedTuple):
    actor: int
    lifetime: int
    number: int


class Intent(NamedTuple):
    route: str
    fee: int
    substitute: bool


class Request(NamedTuple):
    key: Key
    intent: Intent
    attempt: int
    revision: int
    reason: tuple


class Decision(NamedTuple):
    request: Request
    tick: int
    status: str
    used: tuple | None

    def receipt(self):
        # No raw measurements or former shared proof in the reply.
        return self.request.key, self.status, self.tick, self.request.attempt, self.request.revision


class Authority:
    """One serialized owner, including balance and the permanent decisions in this window."""

    def __init__(self, balance):
        self.balance = balance
        self.intents = {}
        self.attempts = {}
        self.latest = {}
        self.reasons = {}
        self.final = {}
        self.charges = []

    def receive(self, tick, q, proofs, read=True, submit=True):
        # Permissions already scoped to the authenticated actor and lifetime.
        if not read:
            return "forbidden"
        if q.intent.fee <= 0:
            return "invalid fee"
        k = q.key
        if self.intents.get(k, q.intent) != q.intent:
            return "intent conflict"
        if not q.intent.substitute and q.reason != mixed:
            return "outside mandate"
        previous = self.attempts.get((k, q.attempt))
        if previous:
            return previous.receipt() if previous.request == q else "attempt conflict"
        head = self.latest.get(k)
        if self.reasons.get((k, q.revision), q.reason) != q.reason:
            return "revision conflict"
        if k in self.final:
            return self.final[k].receipt()
        if not submit:
            return "forbidden"

        self.intents[k] = q.intent
        self.reasons[k, q.revision] = q.reason
        used = None
        if head and q.revision < head.revision:
            status = "stale"
        else:
            self.latest[k] = q
            if q.reason in proofs:
                used = q.reason
            elif q.intent.substitute:
                used = next(iter(proofs), None)
            if used is None:
                status = "retry"
            elif self.balance < q.intent.fee:
                status = "denied"
            else:
                status = "paid"
                self.balance -= q.intent.fee
                self.charges.append((k, tick, q.intent.route, q.intent.fee))
        record = Decision(q, tick, status, used)
        self.attempts[k, q.attempt] = record
        if status in ("paid", "denied"):
            self.final[k] = record
        return record.receipt()


class Applicant:
    """The transport pairs replies with sent requests. A terminal reply may cite an older attempt."""

    def __init__(self):
        self.answers = {}
        self.final = {}
        self.effects = prior["Reader"]()
        self.executed = []

    def deliver(self, sent, receipt):
        if not isinstance(receipt, tuple):
            return
        key, status, _, attempt, revision = receipt
        terminal = status in ("paid", "denied")
        if key != sent.key or (not terminal and
                               (attempt, revision) != (sent.attempt, sent.revision)):
            raise ValueError("wrong response envelope")
        if self.answers.get((key, attempt), receipt) != receipt:
            raise ValueError("changed answer")
        if terminal and self.final.get(key, receipt) != receipt:
            raise ValueError("changed terminal result")
        self.answers[key, attempt] = receipt
        if terminal:
            self.final[key] = receipt
        if status == "paid" and self.effects.confirm(key, receipt[1:]):
            self.executed.append(receipt)


def observations(worlds, independent, joint, event):
    server = base["Observer"](independent, lambda _: None)
    b = B if joint else None
    start = server.prepare(base["pages"](old, 2, b))
    check(server.install(start, base["Calibration"](old, 2, 1)), "start")
    update = base["change"](server, event, b)
    if update:
        check(server.install(*update), event)
    actual = server.read()
    expected = base["expected"](worlds, independent, joint, event, 1)
    check(actual == expected, independent, joint, event)
    return actual.proofs, expected.proofs


def reference(prefix, balance):
    # One application. The generated stream has unique contents per revision and
    # per attempt, with authenticated access. Malformed calls are tested separately.
    valid = [(t, q, reasons) for t, q, reasons in prefix
             if q.intent.substitute or q.reason == mixed]
    unique = [(t, q, reasons) for t, q, reasons in valid
              if t == min(i for i, other, _ in valid if other.attempt == q.attempt)]
    outcomes = []
    for t, q, reasons in unique:
        if any(other.revision > q.revision for i, other, _ in unique if i < t):
            outcomes.append(Decision(q, t, "stale", None))
            continue
        allowed = [p for p in reasons if q.intent.substitute or p == mixed]
        if not allowed:
            outcomes.append(Decision(q, t, "retry", None))
            continue
        proof = min(allowed, key=lambda p: (p != q.reason, reasons.index(p)))
        outcomes.append(Decision(q, t, "paid" if q.intent.fee <= balance else "denied", proof))
        break
    _, last, _ = prefix[-1]
    final = next((r for r in outcomes if r.used), None)
    old_result = next((r for r in outcomes if r.request.attempt == last.attempt), final)
    reply = "outside mandate"
    if valid and valid[-1][0] == prefix[-1][0]:
        reply = (last.key, old_result.status, old_result.tick,
                 old_result.request.attempt, old_result.request.revision)
    charges = []
    if final and final.status == "paid":
        payment = final.request.intent
        charges.append((last.key, final.tick, payment.route, payment.fee))
        balance -= payment.fee
    head = next((r.request for r in reversed(outcomes) if r.status != "stale"), None)
    return reply, balance, charges, outcomes, head, final


def histories():
    worlds = prior["execute_worlds"]()
    events = ("keep", "deny", "limit", "renew", "restore", "reverse", "withdraw", "conflict")
    cuts = {k: observations(worlds, *k) for k in product((False, True), (False, True), events)}
    totals, wrong = Counter(), Counter()
    key = Key(7, 1, 41)
    for cut, broad, initial, loss, reverse, hint in product(
            cuts, (False, True), (0, 2), ("request", "response", "none"),
            (False, True), (mixed, personal, pair, replacement)):
        trace = cut, broad, initial, loss, reverse, hint
        first = Request(key, Intent("detour", 1, broad), 1, 1, mixed)
        revised = first._replace(attempt=2, revision=2, reason=hint)
        retries = (revised, first) if reverse else (first, revised)
        schedule = (first, *retries, revised, revised._replace(attempt=3), first)
        owner, applicant = Authority(initial), Applicant()
        prefix, delivered = [], []
        totals["histories"] += 1
        for t, q in enumerate(schedule):
            if t == 0 and loss == "request":
                continue
            phase = (*cut[:2], "keep") if not t else cut if t < 4 else (True, *cut[1:])
            current, expected = cuts[phase]
            prefix.append((t, q, expected))
            reply = owner.receive(t, q, current)
            result, funds, charges, records, head, final = reference(prefix, initial)
            check((reply, owner.balance, owner.charges, owner.attempts, owner.reasons,
                   owner.latest.get(key), owner.final.get(key), owner.intents) ==
                  (result, funds, charges, {(key, r.request.attempt): r for r in records},
                   {(key, r.request.revision): r.request.reason for r in records}, head, final,
                   {key: first.intent} if records else {}), trace, t, reply, result)
            if records and records[-1].tick == t and records[-1].status == "retry":
                wrong["ignore mandate"] += not broad and bool(expected)
            totals["arrivals"] += 1
            if t == 0 and loss == "response":
                continue
            applicant.deliver(q, reply)
            # Rebuild from delivered replies only. An undisclosed charge cannot trigger effects.
            if isinstance(result, tuple):
                delivered.append(result)
                totals["paid deliveries"] += result[1] == "paid"
            seen = {r[0]: r for r in delivered if r[1] in ("paid", "denied")}
            effects = [r for r in seen.values() if r[1] == "paid"]
            check(applicant.answers == {(r[0], r[3]): r for r in delivered}
                  and applicant.final == seen and applicant.executed == effects
                  and applicant.effects.executed == {r[0]: r[1:] for r in effects},
                  trace, t, delivered)

        totals.update(r.status for r in records)
        totals["confirmed"] += len(applicant.executed)
        totals["substitutions"] += sum(r.used is not None and r.used != r.request.reason
                                      for r in records)
        # Compare only real opportunities to misclassify the same input.
        if final and final.status == "paid":
            wrong["recheck after loss"] += loss == "response" and final.used not in cuts[cut][1]
            wrong["pin to nominated reason"] += final.used != final.request.reason
        wrong["first retry closes application"] += bool(final and records[0].status == "retry")
    check(totals["confirmed"] == totals["paid"], totals)
    wrong["effect per paid delivery"] = totals["paid deliveries"] - totals["confirmed"]
    check(totals == {"histories": 3072, "arrivals": 17408, "paid": 1248, "denied": 1248,
                     "confirmed": 1248, "substitutions": 276, "paid deliveries": 5304,
                     "retry": 1104, "stale": 176}, totals)
    check(wrong == {"first retry closes application": 112, "recheck after loss": 448,
                    "pin to nominated reason": 138, "ignore mandate": 314,
                    "effect per paid delivery": 4056}, wrong)
    print("totals", dict(totals))
    print("wrong", dict(wrong))


def boundaries():
    key = Key(7, 1, 41)
    intent = Intent("detour", 1, True)
    q = Request(key, intent, 1, 1, mixed)
    next_try = q._replace(attempt=2, revision=2, reason=personal)
    owner = Authority(2)

    tick = 0

    def unchanged(request, expected, **access):
        before = {name: value.copy() if hasattr(value, "copy") else value
                  for name, value in vars(owner).items()}
        reply = owner.receive(tick, request, (personal,), **access)
        check(reply == expected and vars(owner) == before, request, access, reply, expected)

    for fee in (0, -1):
        unchanged(q._replace(intent=intent._replace(fee=fee)), "invalid fee")
    unchanged(q, "forbidden", read=False)
    unchanged(q, "forbidden", submit=False)
    check(owner.receive(0, q, ()) == (key, "retry", 0, 1, 1), "missing")
    unchanged(next_try, "forbidden", submit=False)
    unchanged(next_try._replace(attempt=1), "attempt conflict")
    unchanged(next_try._replace(revision=1), "revision conflict")
    changed = (intent._replace(fee=2), intent._replace(route="other"),
               intent._replace(substitute=False))
    for alternative in changed:
        unchanged(q._replace(intent=alternative), "intent conflict")
    tick = 1
    paid = key, "paid", 1, 2, 2
    check(owner.receive(1, next_try, (personal,)) == paid, "new attempt")
    for alternative in changed:
        unchanged(q._replace(intent=alternative), "intent conflict")
    unchanged(q, (key, "retry", 0, 1, 1), submit=False)
    unchanged(next_try, paid, submit=False)
    unchanged(next_try, "forbidden", read=False)
    unchanged(next_try._replace(attempt=3), paid, submit=False)
    unchanged(next_try._replace(attempt=3, revision=1), "revision conflict")
    unchanged(next_try._replace(reason=mixed), "attempt conflict")
    # Separate identities, one shared balance. A terminal refusal stays refused
    # even after an unrelated credit restores funds.
    k2 = key._replace(number=42)
    k3 = key._replace(lifetime=2)
    k4 = key._replace(actor=8)
    check(owner.receive(11, q._replace(key=k2), (mixed,)) == (k2, "paid", 11, 1, 1)
          and owner.receive(12, q._replace(key=k3), (mixed,)) == (k3, "denied", 12, 1, 1)
          and owner.balance == 0, "second application")
    owner.balance += 2
    tick = 12
    unchanged(next_try._replace(key=k3), (k3, "denied", 12, 1, 1))
    check(owner.receive(13, q._replace(key=k4), (mixed,)) == (k4, "paid", 13, 1, 1)
          and owner.balance == 1 and [c[0] for c in owner.charges] == [key, k2, k4],
          "actor identity")
    reader = prior["Reader"]()
    check(reader.confirm(k2, ("paid", 11, 1, 1)) and reader.confirm(key, paid[1:])
          and not reader.confirm(k2, ("paid", 11, 1, 1)), "out-of-order confirmation")
    try:
        reader.confirm(key, ("paid", 99, 2, 2))
    except ValueError:
        check(reader.executed == {k2: ("paid", 11, 1, 1), key: paid[1:]}, "altered effect")
    else:
        raise RuntimeError("accepted conflicting effect")
    print("checked identity, mandate, rights, conflicting retries, refusal after credit and effects")


def reordered():
    key = Key(7, 1, 41)
    q = Request(key, Intent("detour", 1, True), 1, 1, mixed)
    second = q._replace(attempt=2, revision=2, reason=personal)
    query = second._replace(attempt=3)
    for initial, status in ((0, "denied"), (2, "paid")):
        owner, applicant = Authority(initial), Applicant()
        pending = owner.receive(0, q, ())
        settled = owner.receive(1, second, (personal,))
        copy = owner.receive(2, query, (), submit=False)
        check(copy == settled == (key, status, 1, 2, 2), status)
        applicant.deliver(query, copy)
        check(applicant.answers == {(key, 2): settled}, "query is not the deciding attempt")
        invalid = ((second, pending), (q._replace(revision=2), pending),
                   (q._replace(key=key._replace(lifetime=2)), settled),
                   (second, (key, "retry", 1, 2, 2)), (query, (key, status, 2, 3, 2)))
        for sent, response in invalid:
            try:
                applicant.deliver(sent, response)
            except ValueError:
                check(applicant.answers == {(key, 2): settled}
                      and applicant.final == {key: settled}, "wrong envelope changed state")
            else:
                raise RuntimeError("accepted conflicting or misaddressed reply")
        for sent, response in ((q, pending), (second, settled), (q, pending)):
            applicant.deliver(sent, response)
            check(applicant.answers == {(key, 1): pending, (key, 2): settled}
                  and applicant.final == {key: settled}
                  and applicant.executed == ([settled] if initial else []), status, sent)
    print("checked delayed retry replies after paid and denied")


if __name__ == "__main__":
    histories()
    boundaries()
    reordered()
    print("PASS")
