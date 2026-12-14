/// @file
/// @brief Fixed-step upright capsule motor. Positions refer to the centre, +Y is up.
/// Movement sequence follows UE 5.6 CharacterMovementComponent.cpp:5430-5502,7025,7375
/// and Maho 4743f94 PhysicsModule.cpp:4085 (raised, forward, then down for step-up).
#pragma once

#include <GameWorld/SimulationSpatial.h>

#include <algorithm>
#include <cmath>
#include <iterator>
#include <limits>
#include <vector>

namespace Maho::Simulation
{

struct FCharacterConfig
{
	float Radius{}, HalfSegment{}, Speed{}, JumpSpeed{}, Gravity{}, StepHeight{}, MaxSlopeRadians{};

	[[nodiscard]] bool Valid() const noexcept
	{
		return std::isfinite(Radius + HalfSegment + Speed + JumpSpeed + Gravity + StepHeight + MaxSlopeRadians)
			&& Radius > 0 && HalfSegment >= 0 && Speed >= 0 && JumpSpeed >= 0 && Gravity > 0
			&& StepHeight >= 0 && MaxSlopeRadians >= 0 && MaxSlopeRadians < KPi * 0.5f;
	}
};

struct FCharacterState
{
	FVec3 Center{}, Velocity{}, DesiredVelocity{}, ContactPoint{}, ContactNormal{};
	FEntityGuid Support{}, Blocker{};
	bool bGrounded{}, bStepped{}, bHitCeiling{}, bRecovered{};
	std::uint32_t Sweeps{}, TriggerQueries{}, Iterations{};
	FSpatialCounters Counters{};
};

/// The solver records only accepted movement segments for swept trigger checks. Storage is
/// reused across steps. Unresolved contact loops fail the step rather than dropping motion.
class FCharacterMotor
{
public:
	FCharacterState State;
	// Distinguish guard exhaustion from invalid input or unavailable geometry.
	bool bIterationLimit = false;
	FVec3 Unresolved{};
	std::vector<FEntityGuid> Inside, Entered, Exited;

	[[nodiscard]] bool Step(const FSpatialIndex& Index, const FCharacterConfig& Config,
		FVec3 Direction, bool bJump, float Dt, bool bTriggers)
	{
		bIterationLimit = false;
		Unresolved = {};
		if (!Config.Valid() || !std::isfinite(Dt) || Dt <= 0 || !std::isfinite(Direction.LengthSq()))
		{
			return false;
		}
		const FVec3 Origin = State.Center;
		FCharacterState Next;
		Next.Center = Origin;
		const float CosSlope = std::cos(Config.MaxSlopeRadians);
		const FVec3 Up{ 0, 1, 0 };
		// A small representational separation keeps a float contact point rounded into a
		// surface from blocking the next tangent sweep. It scales with world coordinates.
		const float Separation = 4 * std::numeric_limits<float>::epsilon()
			* (std::max)({ Config.Radius + Config.HalfSegment, std::abs(Origin.X),
				std::abs(Origin.Y), std::abs(Origin.Z) });
		if (!(Separation > 0 && Separation < Config.Radius))
		{
			return false;
		}
		FSpatialQuery Q;
		Q.Radius = Config.Radius;
		Q.HalfSegment = Config.HalfSegment;
		Q.Counters = &Next.Counters;
		auto Sweep = [&](FVec3 A, FVec3 Delta)
		{
			Q.Start = A;
			Q.End = A + Delta;
			++Next.Sweeps;
			return Index.Sweep(Q);
		};
		Path.clear();
		auto Move = [&](FVec3 Destination)
		{
			Next.Center = Destination;
			if (bTriggers)
			{
				Path.push_back(Destination);
			}
		};
		// Finite solver guard. On exhaustion the caller gets failure and the previous state.
		constexpr unsigned MaxContactIterations = 16;
		Q.bPenetratingOnly = true;
		for (;;)
		{
			const auto Overlap = Sweep(Next.Center, {});
			if (!Overlap.bValid)
			{
				return false;
			}
			if (!Overlap.bStartPenetrating)
			{
				break;
			}
			if (++Next.Iterations > MaxContactIterations)
			{
				bIterationLimit = true;
				Unresolved = Overlap.Normal * Overlap.Depth;
				return false;
			}
			Next.Center += Overlap.Normal * (Overlap.Depth + Separation);
			Next.bRecovered = true;
		}
		Q.bPenetratingOnly = false;
		Move(Next.Center);
		const float Probe = 2 * Separation;
		const auto Floor = Sweep(Next.Center, -Up * Probe);
		if (!Floor.bValid)
		{
			return false;
		}
		const bool Standing = Floor.bHit && Floor.Normal.Y >= CosSlope && State.Velocity.Y <= 0;
		float Vertical = Standing ? (bJump ? Config.JumpSpeed : 0.0f) : State.Velocity.Y;
		Direction.Y = 0;
		Next.DesiredVelocity = Direction / (std::max)(1.0f, Direction.Length()) * Config.Speed;
		FVec3 Remaining = Next.DesiredVelocity * Dt;
		Next.DesiredVelocity.Y = Vertical;
		const bool CanStep = Standing && Vertical == 0.0f;
		if (CanStep)
		{
			Remaining.Y = -Remaining.Dot(Floor.Normal) / Floor.Normal.Y;
		}
		while (Remaining.LengthSq() > 0)
		{
			if (++Next.Iterations > MaxContactIterations)
			{
				bIterationLimit = true;
				Unresolved = Remaining;
				return false;
			}
			const auto Hit = Sweep(Next.Center, Remaining);
			if (!Hit.bValid || Hit.bStartPenetrating)
			{
				return false;
			}
			if (!Hit.bHit)
			{
				Move(Next.Center + Remaining);
				break;
			}
			Next.Blocker = Hit.Id;
			Next.ContactPoint = Hit.Point;
			Next.ContactNormal = Hit.Normal;
			Move(Next.Center + Remaining * Hit.Fraction + Hit.Normal * Separation);
			Remaining *= 1.0f - Hit.Fraction;
			const bool Walkable = Hit.Normal.Y >= CosSlope;
			if (CanStep && !Walkable && Config.StepHeight > 0 && Remaining.LengthSq() > 0)
			{
				const auto Lift = Sweep(Next.Center, Up * Config.StepHeight);
				if (!Lift.bValid)
				{
					return false;
				}
				if (!Lift.bHit)
				{
					const auto Raised = Next.Center + Up * Config.StepHeight;
					// Clear the capsule edge before testing the support surface.
					const FVec3 Flat{ Remaining.X, 0, Remaining.Z };
					const auto Forward = Flat.Normalized() * (std::max)(Flat.Length(), Config.Radius + Separation);
					const auto Across = Sweep(Raised, Forward);
					if (!Across.bValid)
					{
						return false;
					}
					if (!Across.bHit)
					{
						const auto Landing = Sweep(Raised + Forward, -Up * Config.StepHeight);
						if (!Landing.bValid)
						{
							return false;
						}
						if (Landing.bHit && !Landing.bStartPenetrating && Landing.Normal.Y >= CosSlope
							&& Landing.Fraction < 1)
						{
							Move(Raised);
							Move(Raised + Forward);
							Move(Raised + Forward - Up * (Config.StepHeight * Landing.Fraction)
								+ Landing.Normal * Separation);
							Next.bStepped = true;
							break;
						}
					}
				}
			}
			// Preserve horizontal speed on walkable ground. Never convert wall contact
			// into uphill speed on a slope steeper than the configured limit.
			if (Walkable && CanStep)
			{
				Remaining.Y = -(Remaining.X * Hit.Normal.X + Remaining.Z * Hit.Normal.Z) / Hit.Normal.Y;
			}
			else
			{
				const auto Wall = FVec3{ Hit.Normal.X, 0, Hit.Normal.Z }.Normalized();
				Remaining -= Wall * Remaining.Dot(Wall);
				Remaining.Y = 0;
			}
			if (Remaining.LengthSq() <= Separation * Separation)
			{
				break;
			}
		}

		// Split at the apex: a long step can hit the ceiling and return to the floor.
		const float RiseTime = (std::min)(Dt, (std::max)(0.0f, Vertical / Config.Gravity));
		float TimeLeft = Dt;
		if (RiseTime > 0)
		{
			const float Rise = RiseTime * (Vertical - Config.Gravity * RiseTime * 0.5f);
			const auto Hit = Sweep(Next.Center, Up * Rise);
			if (!Hit.bValid || Hit.bStartPenetrating)
			{
				return false;
			}
			Move(Next.Center + Up * (Rise * Hit.Fraction - (Hit.bHit ? Separation : 0)));
			Next.bHitCeiling = Hit.bHit;
			if (Hit.bHit)
			{
				Next.Blocker = Hit.Id;
				Next.ContactPoint = Hit.Point;
				Next.ContactNormal = Hit.Normal;
				const float Speed = std::sqrt((std::max)(0.0f,
					Vertical * Vertical - 2 * Config.Gravity * Rise * Hit.Fraction));
				TimeLeft -= 2 * Rise * Hit.Fraction / (Vertical + Speed);
				Vertical = 0;
			}
			else
			{
				TimeLeft -= RiseTime;
				Vertical = TimeLeft > 0 ? 0 : Vertical - Config.Gravity * RiseTime;
			}
		}
		if (Vertical <= 0)
		{
			const float Fall = TimeLeft * (Config.Gravity * TimeLeft * 0.5f - Vertical);
			const float Distance = (std::max)(Fall, CanStep ? Config.StepHeight + Probe : Probe);
			const auto Hit = Sweep(Next.Center, -Up * Distance);
			if (!Hit.bValid || Hit.bStartPenetrating)
			{
				return false;
			}
			const float Drop = Distance * Hit.Fraction;
			if (Hit.bHit && Hit.Normal.Y >= CosSlope)
			{
				Next.Support = Hit.Id;
				Next.bGrounded = true;
				Move(Next.Center - Up * Drop + Hit.Normal * Separation);
				Vertical = 0;
			}
			else
			{
				Move(Next.Center - Up * (std::min)(Drop, Fall));
				Vertical -= Config.Gravity * TimeLeft;
			}
		}
		Next.Velocity = (Next.Center - Origin) / Dt;
		Next.Velocity.Y = Vertical;
		if (!std::isfinite(Next.Velocity.LengthSq()))
		{
			return false;
		}
		Next.TriggerQueries = static_cast<std::uint32_t>(Path.size());
		if (bTriggers && !CheckTriggers(Index, Q))
		{
			return false;
		}
		if (!bTriggers)
		{
			Inside.clear();
			Entered.clear();
			Exited.clear();
		}
		State = Next;
		return true;
	}

private:
	// Swept motion also reports a thin trigger traversed entirely during a single step.
	bool CheckTriggers(const FSpatialIndex& Index, FSpatialQuery Q)
	{
		Q.Channel = KTriggerChannel;
		Q.bIncludeTriggers = true;
		Touched.clear();
		Ending.clear();
		for (std::size_t I = 0; I < Path.size(); ++I)
		{
			Q.Start = Path[I];
			Q.End = I + 1 < Path.size() ? Path[I + 1] : Path[I];
			if (!Index.All(Q, Hits))
			{
				return false;
			}
			for (const auto& Hit : Hits)
			{
				if (Hit.bTrigger)
				{
					Touched.push_back(Hit.Id);
					if (I + 1 == Path.size())
					{
						Ending.push_back(Hit.Id);
					}
				}
			}
		}
		const auto Unique = [](auto& List)
		{
			std::sort(List.begin(), List.end());
			List.erase(std::unique(List.begin(), List.end()), List.end());
		};
		Unique(Touched);
		Unique(Ending);
		Entered.clear();
		Exited.clear();
		std::set_difference(Touched.begin(), Touched.end(), Inside.begin(), Inside.end(),
			std::back_inserter(Entered));
		std::set_union(Touched.begin(), Touched.end(), Inside.begin(), Inside.end(),
			std::back_inserter(AllTouched));
		std::set_difference(AllTouched.begin(), AllTouched.end(), Ending.begin(), Ending.end(),
			std::back_inserter(Exited));
		AllTouched.clear();
		Inside.swap(Ending);
		return true;
	}

	std::vector<FVec3> Path;
	std::vector<FSpatialHit> Hits;
	std::vector<FEntityGuid> Touched, Ending, AllTouched;
};

} // namespace Maho::Simulation
