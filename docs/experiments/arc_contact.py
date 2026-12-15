"""Finite exact arc and release experiment, docs/ARC_CONTACT_AND_REVISION.md §3."""
from collections import Counter
from fractions import Fraction as F
from itertools import product
from typing import NamedTuple


TIMES = tuple(F(i, 8) for i in range(1, 5))
Vector = tuple[F, F]


class Result(NamedTuple):
    contact: F | None
    blocked: bool
    constraint: F | None
    incident: Vector | None  # just before first touch, before any simultaneous command
    position: Vector  # at release
    material: Vector
    slip: Vector
    before: Vector  # actual velocity immediately before release
    velocity: Vector  # after command and any simultaneous response
    end: Vector
    final_velocity: Vector


def check(ok, *context):
    if not ok:
        raise RuntimeError(context)


def arc(sign, t):
    denom = t*t + (1-t)**2
    return (1-2*t)/denom, sign*2*t*(1-t)/denom, sign*2/denom


def point_velocity(omega, x, y):
    # Same stationary-axis case as rotating_departure.py, without binary rounding.
    return -omega*y, omega*x


def first_on_base(sign, b, c, d):
    """Wall stays above the lower arc. Upper gap strictly decreases until t=1/2."""
    def gap(t):
        return b - c*t - arc(sign, t)[1]

    if sign < 0 or gap(d) > 0:
        return None
    if gap(d) == 0:
        return d
    lo, hi = F(0), F(1, 2)
    while hi - lo > TIMES[0]:
        mid = (lo + hi) / 2
        if mid >= d:
            hi = mid
            continue
        value = gap(mid)
        if value > 0:
            lo = mid
        elif value < 0:
            hi = mid
        else:
            check(0 < mid < d, "root outside supported interval", mid, d)
            return mid
    raise ValueError("earlier contact outside the exact eighth-second grid")


def solve(sign, b, c, d, j):
    """Point below y=b-ct, with world y velocity increment j on release at d."""
    b, c, d, j = map(F, (b, c, d, j))
    if sign not in (-1, 1) or not b > c >= 0 or not 0 < d <= F(1, 2):
        raise ValueError((sign, b, c, d, j))
    contact = first_on_base(sign, b, c, d)
    incident = constraint = None
    if contact is not None:
        px, py, rate = arc(sign, contact)
        incident = point_velocity(rate, px, py)
        if contact < d:
            constraint = contact

    x, y, omega = arc(sign, d)
    drive_x = -omega*y
    wall = b - c*d
    if constraint is not None:
        y = wall
    material = point_velocity(omega, x, y)
    slip = (drive_x-material[0], -c-material[1]) if constraint is not None else (F(0), F(0))
    before = material[0]+slip[0], material[1]+slip[1]
    vx, vy = before[0], before[1]+j
    closing = vy + c
    if y == wall and closing > 0:
        vy = -c
        if constraint is None:
            constraint = d
    elif y < wall and closing > 0:
        hit = d + (wall-y)/closing
        if hit <= 1:
            contact, incident = hit, (vx, vy)
            if hit < 1:
                constraint = hit

    end_y = y + (1-d)*vy
    final_vy = vy
    if constraint is not None and constraint > d:
        end_y = b-c
        final_vy = -c
    return Result(contact, constraint is not None, constraint, incident, (x, y), material,
                  slip, before, (vx, vy), (x+(1-d)*vx, end_y), (vx, final_vy))


def curve(sign, t):
    """Reference from quotient derivatives, independent of angular velocity."""
    denom, gradient = 1-2*t+2*t*t, 4*t-2
    x, y = (1-2*t)/denom, sign*(1/denom-1)
    return x, y, (-2-x*gradient)/denom, -sign*gradient/denom**2


def reference(sign, h, b, c, d, j):
    # By construction h is the first root for continuous upper-arc following.
    earlier = sign > 0 and h < d
    x, y, dx, dy = curve(sign, d)
    height = b-c*d if earlier else y
    before = dx, -c if earlier else dy
    # Express Q in the rotating frame. Differentiate R(t)q with q held fixed.
    qx, qy = x*x + y*height, -y*x + x*height
    material = dx*qx-dy*qy, dy*qx+dx*qy
    # R times the derivative of the changing local coordinates.
    qdx = 2*x*dx + dy*height + y*before[1]
    qdy = -dy*x-y*dx + dx*height + x*before[1]
    slip = x*qdx-y*qdy, y*qdx+x*qdy

    # Compare the unimpeded endpoint with the wall, then interpolate signed gaps.
    free_v = before[1]+j
    free_end = height + free_v*(1-d)
    over = free_end - (b-c)
    t = incoming = None
    if sign > 0 and h <= d:
        t, incoming = h, curve(sign, h)[2:]
    elif over >= 0:
        gap = b-c*d-height
        t, incoming = (gap + d*over)/(gap+over), (dx, free_v)
    blocked = earlier or over > 0
    outgoing = (dx, -c if height == b-c*d and over > 0 else free_v)
    end = x+dx*(1-d), min(free_end, b-c)
    return Result(t, blocked, t if blocked else None, incoming, (x, height), material,
                  slip, before, outgoing, end, (dx, -c if over > 0 else free_v))


def boundaries():
    b, c, d = F(7, 10), F(2, 5), F(1, 4)
    tie = solve(1, b, c, d, -3)
    check(tie.contact == d and not tie.blocked and tie.position == (F(4, 5), F(3, 5))
          and tie.before == (F(-48, 25), F(64, 25)) and tie.velocity[1] == F(-11, 25)
          and tie.end[1] == F(27, 100), tie)
    stop = solve(1, b, c, d, 0)
    check(stop.constraint == d and stop.velocity[1] == -c and stop.end[1] == b-c, stop)
    check(solve(-1, b, c, d, 0).contact is None, "lower arc")
    tangent = solve(1, 1, 0, F(1, 2), 0)
    check(tangent.contact == F(1, 2) and not tangent.blocked
          and tangent.velocity == (-4, 0) and tangent.end == (-2, 1), tangent)
    endpoint = solve(1, F(73, 25), c, d, 0)
    check(endpoint.contact == 1 and not endpoint.blocked and endpoint.end[1] == F(63, 25)
          and endpoint.final_velocity == tie.before, endpoint)
    try:
        solve(1, F(1, 2), 0, d, 0)
    except ValueError:
        pass
    else:
        raise RuntimeError("unresolved root classified")
    print("tie", tie.contact, "closing before/after", tie.before[1]+c, tie.velocity[1]+c,
          "response first would give", -c-3, "tangent", tangent.contact, "endpoint", endpoint.contact)


def run():
    boundaries()
    counts, trials, wrong = Counter(), Counter(), Counter()
    first = {}

    def compare(name, observed, expected):
        trials[name] += 1
        if observed != expected:
            wrong[name] += 1
            first.setdefault(name, (case, observed, expected))

    for case in product((-1, 1), TIMES, (F(1, 8), F(1, 4)), TIMES, (0, -5)):
        sign, h, c, d, j = case
        b = curve(1, h)[1] + c*h
        actual = solve(sign, b, c, d, j)
        wanted = reference(sign, h, b, c, d, j)
        check(actual == wanted, case, actual, wanted)
        t = actual.contact
        counts["none" if t is None else "early" if t < d else "tie" if t == d else "late"] += 1
        counts["blocked"] += actual.blocked
        counts["contact_only"] += t is not None and not actual.blocked
        if t is not None:
            # With the wall frozen at b the whole prefix up to t is still clear.
            height = (curve(sign, t)[1] if t <= d
                      else actual.position[1] + (t-d)*actual.velocity[1])
            check(height == b-c*t, "zero gap", case, height)
            compare("frozen_wall_gap_at_contact", b-height, F(0))
        # The chord and the wall are affine, so endpoint gaps decide the prefix.
        y0, y1 = curve(sign, F(0))[1], curve(sign, F(1))[1]
        chord_gap = b-c*d - ((1-d)*y0 + d*y1)
        compare("chord_touch_by_release", min(b-y0, chord_gap) <= 0, t is not None and t <= d)
        compare("read_center_only", actual.slip, actual.before)
        if sign > 0 and h < d:
            compare("ideal_release_position", curve(sign, d)[:2], actual.position)
            compare("ignore_slip", actual.material, actual.before)
        if sign > 0 and h == d:
            compare("respond_before_command", -c+j, actual.velocity[1])
        if sign > 0 and h > d:
            compare("reuse_arc_after_release", h, t)

    check(counts == dict(none=76, blocked=44, contact_only=8, tie=16, early=24, late=12),
          "coverage", counts)
    expected_controls = dict(chord_touch_by_release=(128, 40), frozen_wall_gap_at_contact=(52, 52),
                             ideal_release_position=(24, 24), ignore_slip=(24, 24),
                             read_center_only=(128, 128), respond_before_command=(16, 8),
                             reuse_arc_after_release=(24, 24))
    check({k: (trials[k], wrong[k]) for k in trials} == expected_controls,
          "controls", trials, wrong)
    print("cases", sum(counts[k] for k in ("none", "early", "tie", "late")), dict(counts))
    for name in sorted(trials):
        print(name, "trials", trials[name], "wrong", wrong[name],
              "first((sign,h,c,d,j),control,expected)", first.get(name))
    print("PASS")


if __name__ == "__main__":
    run()
