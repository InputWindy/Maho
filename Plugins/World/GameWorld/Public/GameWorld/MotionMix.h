/// @file Ordered horizontal motion proposals. See docs/ME09_COMPOSITION.md.
#pragma once

#include <GameWorld/CharacterMotion.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <limits>
#include <span>

namespace Maho::Simulation
{

enum class EMotionMixType : std::uint8_t { Add, Override, Limit };

/// Metres per second in the query frame. Keep unused fields zero.
/// Priority applies to overrides. Limits apply to the final horizontal sum.
struct FMotionLayer
{
	std::uint64_t Source{};
	EMotionMixType Type{};
	FVec3 Velocity{};
	std::int32_t Priority{};
	float MaxSpeed{};
};

/// Sources must be strictly increasing. Lower keys win equal priority.
/// The result includes all external motion. Failure leaves Out untouched.
[[nodiscard]] inline bool MixMotion(const FCharacterMotionInput& Base, std::span<const FMotionLayer> Layers,
	FCharacterMotionInput& Out) noexcept
{
	auto Extra = FVec3d::FromFloat(Base.ExternalVelocity);
	if (!Extra.IsFinite() || Extra.Y != 0 || Base.GroundVelocity.Y != 0
		|| !FVec3d::FromFloat(Base.AirVelocity).IsFinite() || !FVec3d::FromFloat(Base.GroundVelocity).IsFinite())
	{
		return false;
	}

	const FMotionLayer* Winner = nullptr;
	double Limit = std::numeric_limits<double>::infinity();
	for (std::size_t I = 0; I < Layers.size(); ++I)
	{
		const auto& Layer = Layers[I];
		const auto Velocity = FVec3d::FromFloat(Layer.Velocity);
		if ((I && Layers[I - 1].Source >= Layer.Source) || !Velocity.IsFinite() || Velocity.Y != 0
			|| (Layer.Type != EMotionMixType::Override && Layer.Priority)
			|| (Layer.Type != EMotionMixType::Limit && Layer.MaxSpeed != 0)) { return false; }
		switch (Layer.Type)
		{
		case EMotionMixType::Add:
			Extra += Velocity;
			break;
		case EMotionMixType::Override:
			if (!Winner || Layer.Priority > Winner->Priority) { Winner = &Layer; }
			break;
		case EMotionMixType::Limit:
			if (!std::isfinite(Layer.MaxSpeed) || Layer.MaxSpeed < 0 || Velocity != FVec3d{}) { return false; }
			Limit = (std::min)(Limit, static_cast<double>(Layer.MaxSpeed));
			break;
		default:
			return false;
		}
	}

	// Widen before summing and squaring. Even a sum beyond float range can
	// have a representable capped velocity. Keep the vertical rate separate.
	const auto Cap = Limit * Limit;
	const auto Compose = [&](FVec3 Velocity, FVec3& Result)
	{
		auto Sum = Extra + FVec3d::FromFloat(Velocity);
		Sum.Y = 0;
		const auto Square = Sum.LengthSq();
		if ((std::min)(Square, Cap) > (std::numeric_limits<float>::max)()) { return false; }
		if (Square > Cap) { Sum = Sum * (Limit / std::sqrt(Square)); }
		Result = Sum.ToFloat();
		// The nearest floats may round outside the speed disk, particularly
		// for subnormal caps. One inward representable step bounds each axis.
		if (std::isfinite(Cap) && FVec3d::FromFloat(Result).LengthSq() > Cap)
		{
			Result.X = std::nextafter(Result.X, 0.0f);
			Result.Z = std::nextafter(Result.Z, 0.0f);
		}
		return true;
	};

	FCharacterMotionInput Mixed{};
	if (!Compose(Winner ? Winner->Velocity : Base.GroundVelocity, Mixed.GroundVelocity)) { return false; }
	if (Winner) { Mixed.AirVelocity = Mixed.GroundVelocity; }
	else if (!Compose(Base.AirVelocity, Mixed.AirVelocity)) { return false; }
	Mixed.AirVelocity.Y = Base.AirVelocity.Y;
	if (!std::isfinite(Mixed.AirVelocity.LengthSq()) || !std::isfinite(Mixed.GroundVelocity.LengthSq()))
	{
		return false;
	}
	Out = Mixed;
	return true;
}

} // namespace Maho::Simulation
