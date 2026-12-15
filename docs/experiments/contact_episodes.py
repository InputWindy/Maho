"""Exact piecewise contact experiment, docs/CONTACT_IDENTITY_AND_RECOVERY.md §3."""
from collections import Counter
from fractions import Fraction as F
from itertools import product
from pathlib import Path
from runpy import run_path
from typing import NamedTuple


arc = run_path(str(Path(__file__).with_name("arc_contact.py")))
MODES = ("none", "sim", "mid", "end", "catch", "last")
ONE = F(1)


class Episode(NamedTuple):
    wall: str
    start: F
    end: F
    block: F | None


def check(ok, *details):
    if not ok:
        raise RuntimeError(details)


def sweep(wall, t, q, v, limit, segments):
    """Along either outward normal, q <= limit. Adjacent zero sets form one episode."""
    contacts = []
    for stop, speed in segments:
        gap, closing, dt = limit-q, v-speed, stop-t
        check(gap >= 0 and dt > 0, wall, gap, dt)
        limit += speed*dt
        q += v*dt
        if gap == 0 or closing*dt >= gap:
            start = t if gap == 0 else t + gap/closing
            end = start if closing < 0 else stop
            block = start if closing > 0 and start < stop else None
            if block is not None:
                q, v = limit, speed
            if contacts and contacts[-1].end == start:
                prior = contacts.pop()
                start = prior.start
                if prior.block is not None:
                    block = prior.block
            contacts.append(Episode(wall, start, end, block))
        check(q <= limit, wall, q, limit)
        t = stop
    return contacts, q, v


def solve(d, c, j, b, turn, extra, side):
    check(arc["first_on_base"](1, b, c, d) == d, b, c, d)
    x, y, rate = arc["arc"](1, d)
    vx, vy = arc["point_velocity"](rate, x, y)
    segments = [(ONE, -c)] if turn is None else [(turn, -c), (ONE, -c-extra)]
    rows, y, vy = sweep("H", d, y, vy+j, b-c*d, segments)
    if side is None:
        x += vx*(1-d)
    else:
        # x decreases on the upper arc, so x(d) >= side also clears the prefix.
        more, neg_x, neg_v = sweep("V", d, -x, -vx, -side, [(ONE, F(0))])
        rows.extend(more)
        x, vx = -neg_x, -neg_v
    return tuple(rows), (x, y), (vx, vy)


def reference(d, c, j, mode):
    """Constructed meeting times and free endpoint versus wall endpoint."""
    x, y, vx, vy = arc["curve"](1, d)
    span = 1-d
    closing = vy+j+c
    free_y = y + (vy+j)*span
    wall_y = y - c*span
    speed = -c
    if mode in ("catch", "last"):
        # Gap after one quarter at the separating command, closed over 2 or 3 quarters.
        speed = vy-5 - (5-vy-c) / (2 if mode == "catch" else 3)
        wall_y = y - c*span/4 + speed*3*span/4

    if closing < 0:
        rows = [Episode("H", d, d, None)]
        if mode == "catch":
            rows.append(Episode("H", 1-span/4, ONE, 1-span/4))
        elif mode == "last":
            rows.append(Episode("H", ONE, ONE, None))
    else:
        first = d if closing > 0 else (1-3*span/4 if speed < -c else None)
        rows = [Episode("H", d, ONE, first)]

    end_x = x + vx*span
    if mode in ("sim", "mid", "end"):
        hit = {"sim": d, "mid": (1+d)/2, "end": ONE}[mode]
        rows.append(Episode("V", hit, ONE, hit if hit < 1 else None))
        if hit < 1:
            end_x, vx = x + vx*(hit-d), F(0)
    return tuple(rows), (end_x, min(free_y, wall_y)), (vx, speed if free_y > wall_y else vy+j)


def cases():
    for d, c in product(arc["TIMES"], (F(1, 8), F(1, 4))):
        x, y, vx, vy = arc["curve"](1, d)
        b = y + c*d
        for j, mode in product((F(0), -vy-c, F(-5)), MODES):
            side = turn = None
            extra = F(0)
            if mode in ("sim", "mid", "end"):
                share = {"sim": F(0), "mid": F(1, 2), "end": ONE}[mode]
                side = x + vx*(1-d)*share
            if mode in ("catch", "last"):
                turn = d + (1-d)/4
                target = d + (1-d)*(F(3, 4) if mode == "catch" else ONE)
                # The wall must both close the gap at the turn and overcome separation.
                opening = 5-vy-c
                extra = opening + opening*(turn-d)/(target-turn)
            case = d, c, j, mode
            actual = solve(d, c, j, b, turn, extra, side)
            wanted = reference(*case)
            check(actual == wanted, case, actual, wanted)
            yield case, actual[0]


def main():
    totals, errors, first = Counter(), Counter(), {}

    def compare(name, observed, expected):
        if observed != expected:
            errors[name] += 1
            first.setdefault(name, (case, observed, expected))

    for case, rows in cases():
        d, c, j, mode = case
        touched = {i for i, row in enumerate(rows) if row.start <= d}
        blocked = {i for i, row in enumerate(rows) if row.block is not None}
        early = {i for i in blocked if rows[i].block <= d}
        earliest = min((rows[i].block for i in blocked), default=None)
        check((earliest is not None and earliest <= d) == bool(early), case)
        check(early <= touched and (0 in early) == (j == 0)
              and bool(early) == (j == 0 or mode == "sim"), case, rows)
        totals.update(cases=1, episodes=len(rows), constrained=len(blocked),
                      step=bool(blocked), by_release=bool(early), original=0 in early)
        compare("summary", bool(touched and blocked), bool(early))
        compare("pair", any(rows[i].wall == rows[k].wall for i in touched for k in blocked),
                bool(early))
        compare("episode_without_time", bool(touched & blocked), bool(early))
        compare("time_without_wall_for_first_H", any(rows[i].block == rows[0].start
                                                     for i in blocked), 0 in early)
        compare("pair_for_first_H_whole_step", any(rows[i].wall == "H" for i in blocked),
                0 in blocked)

    check(totals == dict(cases=144, episodes=232, constrained=120,
                         step=104, by_release=64, original=48), totals)
    check(errors == dict(summary=40, pair=24, episode_without_time=16,
                         time_without_wall_for_first_H=16, pair_for_first_H_whole_step=8), errors)
    print(dict(totals))
    for name in sorted(errors):
        print(name, "wrong", errors[name], "first((d,c,j,mode),control,expected)", first[name])
    print("PASS")


if __name__ == "__main__":
    main()
