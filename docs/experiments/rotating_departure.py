"""Departure from a rotating base, docs/CONTACT_SCOPE_AND_DEPARTURE.md §4."""
from collections import Counter
from itertools import product
from math import cos, fsum, isfinite, pi, sin, ulp
from typing import NamedTuple


class Case(NamedTuple):
    k: int  # signed quarter turns in one second
    profile: str
    foot: complex  # vectors are x + yj
    center_v: complex
    origin: complex  # local offset of component origin from center of mass
    command: complex
    inherit: bool


class Departure(NamedTuple):
    position: complex
    own: complex
    velocity: complex
    later: complex


def check(ok, *context):
    if not ok:
        raise RuntimeError(context)


def rotate(vector, quarters):
    return vector * (1, 1j, -1, -1j)[quarters % 4]


def point_velocity(v, omega, arm):
    # Box2D v3.1.1 src/body.c:825-840 b2Body_GetWorldPointVelocity
    # and include/box2d/math_functions.h:167-170 b2CrossSV.
    return v + complex(-omega * arm.imag, omega * arm.real)


def depart(case, omega):
    radius = rotate(case.foot, case.k)
    position = case.center_v + radius
    own = rotate(case.command, case.k)
    velocity = own
    if case.inherit:
        if omega is None:
            if radius:
                return None
            velocity += case.center_v
        else:
            offset = rotate(case.origin, case.k)
            at_origin = point_velocity(case.center_v, omega, offset)
            velocity += point_velocity(at_origin, omega, radius - offset)
    return Departure(position, own, velocity, position + velocity / 2)


# One-sided derivative at t=1. Degree-four interpolation has component error
# <= h^4 max|x^(5)|/5. Radius <= 2, |theta'| and |theta''| <= 4pi, theta'''=0.
# Roundoff allowance assumes binary64 and sin/cos within two ulps of unity
# in absolute error on [-2pi, 2pi]. Dyadic times and progress are exact here.
# Budget 64 ulps of unity per weighted input (angle, rotation, sum and
# multiplication before fsum), amplified by the stencil's absolute weight sum.
H = 2.0 ** -12
A = 4 * pi
M5 = 2 * (A**5 + 10 * A**4 + 15 * A**3)
WEIGHTS = (25, -48, 36, -16, 3)
TRUNCATION = M5 * H**4 / 5
ROUNDOFF = 64 * ulp(1.0) * sum(map(abs, WEIGHTS)) / (12 * H)
LIMIT = TRUNCATION + ROUNDOFF


def reference(case):
    def position(t):
        progress = {"uniform": t, "accelerate": t*t, "stop": 2*t - t*t}[case.profile]
        angle = case.k * pi / 2 * progress
        return case.center_v * t + case.foot * complex(cos(angle), sin(angle))

    points = [position(1 - i * H) for i in range(5)]
    dx = fsum(w * p.real for w, p in zip(WEIGHTS, points)) / (12 * H)
    dy = fsum(w * p.imag for w, p in zip(WEIGHTS, points)) / (12 * H)
    foot, own = case.foot, case.command
    for _ in range(case.k % 4):
        foot = complex(-foot.imag, foot.real)
        own = complex(-own.imag, own.real)
    start = case.center_v + foot
    velocity = own + complex(dx, dy) if case.inherit else own
    return Departure(start, own, velocity, start + 0.5 * velocity)


def component_error(delta):
    check(isfinite(abs(delta)), "nonfinite", delta)
    return max(abs(delta.real), abs(delta.imag))


def run():
    example = Case(1, "uniform", 1, 0, 0, 1, True)
    check(depart(example, pi/2) == Departure(1j, 1j, -pi/2 + 1j, -pi/4 + 1.5j), "quarter")
    check(depart(example._replace(profile="stop"), 0).later == 1.5j, "stop")
    factors = {"uniform": 1, "accelerate": 2, "stop": 0}
    grid = product((-4, -1, 0, 1, 4), factors, (0, 1, -1, 2j), (0, 2-1j),
                   (0, 1), (0, 1), (False, True))
    failures, first = Counter(), {}
    total = rejected = 0
    peak_v = peak_x = 0.0
    for row in grid:
        case = Case(*row)
        total += 1
        omega = case.k * pi / 2 * factors[case.profile]
        actual, wanted = depart(case, omega), reference(case)
        check(actual.position == wanted.position and actual.own == wanted.own, "axes", case)
        dv = component_error(actual.velocity - wanted.velocity)
        dx = component_error(actual.later - wanted.later)
        check(dv <= LIMIT and dx <= LIMIT / 2, "departure", case, actual, wanted)
        peak_v, peak_x = max(peak_v, dv), max(peak_x, dx)

        missing = depart(case, None)
        if case.inherit and case.foot:
            check(missing is None, "missing angular velocity accepted", case)
            rejected += 1
        else:
            check(missing == actual, "unnecessary dependency", case)

        wrong = {"local_command": actual.velocity - actual.own + case.command}
        if case.inherit:
            arm = rotate(case.foot - case.origin, case.k)
            wrong.update(center=actual.own + case.center_v,
                         mixed_origin=actual.own + point_velocity(case.center_v, omega, arm),
                         chord=actual.own + (actual.position - case.foot),
                         twice=actual.velocity + (actual.velocity - actual.own))
        for name, velocity in wrong.items():
            if component_error(velocity - wanted.velocity) > LIMIT:
                failures[name] += 1
                first.setdefault(name, (case, actual.velocity, velocity))

    check((total, rejected) == (960, 360), "coverage", total, rejected)
    check(failures == dict(center=192, mixed_origin=128, chord=240, twice=336, local_command=192),
          "controls", failures)
    print(f"cases={total} missing_rejected={rejected} missing_unneeded={total-rejected}")
    print(f"h={H} truncation={TRUNCATION:.9g} roundoff={ROUNDOFF:.9g} limit={LIMIT:.9g}")
    print(f"max_component_error velocity={peak_v:.9g} after_half_second={peak_x:.9g}")
    for name in sorted(failures):
        print(name, failures[name], "first(input,velocity,control)", first[name])
    print("PASS")


if __name__ == "__main__":
    run()
