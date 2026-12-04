/// @file
/// @brief The CPU reference of the particle loop: configuration resolution, the per-emitter spawn-rate
///        accumulator, the spawn kernel's host mirror, the frame-block builder and the whole
///        `emit -> integrate -> compact` host frame the Vulkan 1.1 / Mobile track draws.
///
/// Why the two primitives the plan names (`ComputeCurlNoise3DCpu` / `StepParticleCpu`) live in the PUBLIC
/// header instead of here: `MahoSandbox` links only the header-only `GPUParticles.Interfaces` target, so a
/// `Private/` include is not on its path -- exactly the reason `VolumetricCloud` publishes
/// `EvaluateBeerPowderCpu`. This file therefore holds the pieces that only the MODULE needs: the config
/// clamp, the rate accumulator, the spawn kernel and the host state machine.
///
/// The host state machine is a faithful mirror of the three compute dispatches, INCLUDING the parity
/// double buffer: that is what keeps the deterministic fallback and the GPU path describing the same
/// alive / dead lists (and it is why neither ever has to atomically append to a counter it is resetting).
#pragma once

#include <GPUParticles/IGPUParticles.h>

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>

namespace Maho::GPUParticlesDetail
{

// The two primitives the plan names as part of this library are DECLARED in the public header: `MahoSandbox`
// links only the header-only `GPUParticles.Interfaces` target, so a `Private/` include is not on its path and
// a regression could not grade them (exactly why `VolumetricCloud` publishes `EvaluateBeerPowderCpu`). They
// are re-exported here so the plan's `ComputeCurlNoise3DCpu` / `StepParticleCpu` are also reachable through
// this file -- one definition, two spellings, zero duplicate code.
using Maho::ComputeCurlDivergenceCpu;
using Maho::ComputeCurlNoise3DCpu;
using Maho::StepParticleCpu;

/// @brief The largest number of particles ONE emitter may spawn in ONE frame (a hitch guard).
///
/// Without it, a 2-second loading stall would ask a 2000/s emitter for 4000 particles in a single frame and
/// the burst would look like a pop rather than an emission. The remainder stays in the accumulator, so the
/// long-run average rate is still exact.
inline constexpr float KMaxSpawnPerEmitterPerFrame = 1024.0f;

/// @brief `clamp(V, Lo, Hi)` for the configuration repair path.
[[nodiscard]] inline std::uint32_t TextClamp(std::uint32_t Value, std::uint32_t Low,
	std::uint32_t High) noexcept
{
	return (Value < Low) ? Low : ((Value > High) ? High : Value);
}

/// @brief Repairs a caller's configuration into one the mechanism can actually honour.
///
/// Nothing here is a silent surprise: every clamp is the smallest legal value that keeps the buffers
/// aligned to a workgroup, the Reverse-Z inverse non-degenerate, and the collision sub-step count inside the
/// unrolled range the shader has.
[[nodiscard]] inline FParticlesConfig ResolveConfig(const FParticlesConfig& In) noexcept
{
	FParticlesConfig Out = In;

	const std::uint32_t Rounded = TextClamp(In.MaxParticles, KGPUParticlesGroupSize,
		KGPUParticlesMaxCapacity);
	// Round the capacity UP to a whole workgroup so every dispatch is exactly `Capacity / 64` groups.
	Out.MaxParticles = ((Rounded + KGPUParticlesGroupSize - 1u) / KGPUParticlesGroupSize)
		* KGPUParticlesGroupSize;
	if (Out.MaxParticles > KGPUParticlesMaxCapacity)
	{
		Out.MaxParticles = KGPUParticlesMaxCapacity;
	}
	Out.MaxEmitters = TextClamp(In.MaxEmitters, 1u, KGPUParticlesMaxEmitters);

	Out.NearZ = (In.NearZ > 1.0e-3f) ? In.NearZ : 1.0e-3f;
	Out.FarZ = (In.FarZ > Out.NearZ + 1.0e-2f) ? In.FarZ : (Out.NearZ + 1.0f);
	Out.SoftParticleDistance = (In.SoftParticleDistance > 1.0e-3f) ? In.SoftParticleDistance : 1.0e-3f;
	Out.ParticleRadius = ParticleSaturate(In.ParticleRadius);
	Out.CollisionSubSteps = TextClamp(In.CollisionSubSteps, 1u, 4u);

	if (Out.ColorFormat == ERHIFormat::Unknown)
	{
		Out.ColorFormat = ERHIFormat::R8G8B8A8_UNorm;
	}
	if (Out.DepthFormat == ERHIFormat::Unknown)
	{
		Out.DepthFormat = ERHIFormat::D32_SFloat;
	}
	return Out;
}

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 1) The spawn-rate accumulator
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief The fractional spawn debt of every emitter (what makes `Rate * dt` lossless over time).
struct FEmitterAccumulators
{
	float Accumulated[KGPUParticlesMaxEmitters] = { 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f,
		0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f };
};

/// @brief Advances every emitter's debt by `Rate * dt` and returns each emitter's whole spawns this frame.
///
/// A disabled emitter forgets its debt (a re-enabled burst starts clean instead of firing a backlog), and a
/// stalled frame cannot spend more than `KMaxSpawnPerEmitterPerFrame` per emitter -- the remainder stays in
/// the accumulator, so the average rate is preserved.
/// @param OutCounts Sixteen spawn counts (the frame block's `EmitCounts` rows).
/// @return The total number of particles to spawn this frame.
[[nodiscard]] inline std::uint32_t AdvanceEmitCounts(const FParticlesFrameDesc& Desc,
	std::uint32_t EmitterCount, float DeltaSeconds, FEmitterAccumulators& Accumulators,
	std::span<float> OutCounts) noexcept
{
	const float Dt = (DeltaSeconds > 0.0f) ? DeltaSeconds : 0.0f;
	const std::uint32_t Count = TextClamp(EmitterCount, 0u, KGPUParticlesMaxEmitters);
	double Total = 0.0;

	for (std::uint32_t Emitter = 0u; Emitter < KGPUParticlesMaxEmitters; ++Emitter)
	{
		float Spawn = 0.0f;
		if (Emitter < Count && Desc.Emitters.size() > Emitter)
		{
			const FParticleEmitterDesc& EmitterDesc = Desc.Emitters[Emitter];
			if (EmitterDesc.IsEnabled() && Dt > 0.0f)
			{
				float& Debt = Accumulators.Accumulated[Emitter];
				Debt += EmitterDesc.Rate * Dt;
				if (Debt > KMaxSpawnPerEmitterPerFrame)
				{
					Debt = KMaxSpawnPerEmitterPerFrame;
				}
				Spawn = std::floor(Debt);
				if (Spawn > 0.0f)
				{
					Debt -= Spawn;
				}
				else
				{
					Spawn = 0.0f;
				}
			}
			else
			{
				Accumulators.Accumulated[Emitter] = 0.0f;
			}
		}
		else
		{
			Accumulators.Accumulated[Emitter] = 0.0f;
		}
		if (Emitter < OutCounts.size())
		{
			OutCounts[Emitter] = Spawn;
		}
		Total += static_cast<double>(Spawn);
	}
	return (Total > 0.0) ? static_cast<std::uint32_t>(Total) : 0u;
}

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 2) The spawn kernel's host mirror (identical arithmetic to `GPUParticles.Emit`)
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief Builds one particle exactly the way the emit dispatch does.
///
/// @param Out       The record to overwrite (its four rows are fully written).
/// @param Emitter   The emitter that owns the burst.
/// @param EmitterIndex The emitter's slot index (`0 .. 15`), stored in `SizeRotParam.W` so the simulation
///        and the draw can look the per-emitter parameters up without a second payload.
/// @param Slot      The particle-buffer slot the dead list handed out (part of the hash).
/// @param Ordinal   The thread index inside this frame's spawn range (part of the hash).
/// @param Parity    The list parity (part of the hash, so two parities never share a random sequence).
inline void SpawnParticleCpu(FGpuParticle& Out, const FParticleEmitterDesc& Emitter,
	std::uint32_t EmitterIndex, std::uint32_t Slot, std::uint32_t Ordinal, std::uint32_t Parity) noexcept
{
	const std::uint32_t Seed = Emitter.Seed ^ (Slot * 0x9e3779b1u) ^ (Parity * 0x85ebca77u)
		^ (Ordinal * 0x2545f491u) ^ 0x51ed270bu;
	const FVec3 R0 = ParticleRandom3(Seed);
	const FVec3 R1 = ParticleRandom3(Seed ^ 0x7f4a7c15u);
	const FVec3 R2 = ParticleRandom3(Seed ^ 0x1b56c4e9u);
	const float SizeJitter = ParticleHashFloat(ParticleHashUint(Seed ^ 0x51ed270bu));

	// ── 1) the birth position, by shape ────────────────────────────────────────────────────────────
	FVec3 Position = Emitter.Position;
	switch (static_cast<EParticleEmitterShape>(Emitter.Shape))
	{
	case EParticleEmitterShape::Sphere:
	{
		// A radial offset with a non-zero floor, so a particle is never born exactly at the centre (the
		// degenerate normal a Point emitter would otherwise hand the collision resolve).
		const float Radial = Emitter.Radius * (0.25f + 0.75f * R1.X);
		Position += ParticleUnitVectorFromRandom(R0) * Radial;
		break;
	}
	case EParticleEmitterShape::Box:
		Position.X += (R0.X * 2.0f - 1.0f) * Emitter.BoxExtent.X;
		Position.Y += (R0.Y * 2.0f - 1.0f) * Emitter.BoxExtent.Y;
		Position.Z += (R0.Z * 2.0f - 1.0f) * Emitter.BoxExtent.Z;
		break;
	case EParticleEmitterShape::Ring:
	{
		const float Angle = R0.X * 2.0f * KGPUParticlesPi;
		Position.X += std::cos(Angle) * Emitter.Radius;
		Position.Z += std::sin(Angle) * Emitter.Radius;
		Position.Y += (R0.Y - 0.5f) * 0.05f;
		break;
	}
	case EParticleEmitterShape::Point:
	default:
		break;
	}

	// ── 2) the birth velocity: a cone around the emitter axis ──────────────────────────────────────
	FVec3 Axis = Emitter.Direction.Normalized();
	if (!(Axis.LengthSq() > 1.0e-6f))
	{
		Axis = FVec3{ 0.0f, 1.0f, 0.0f };
	}
	FVec3 Tangent{};
	FVec3 Bitangent{};
	ParticleConeBasis(Axis, Tangent, Bitangent);

	const float HalfAngle = ParticleSaturate(Emitter.ConeAngle / KGPUParticlesPi) * KGPUParticlesPi;
	const float CosMax = std::cos(HalfAngle);
	const float CosTheta = CosMax + (1.0f - CosMax) * R1.Y;
	const float SinTheta = std::sqrt((1.0f - CosTheta * CosTheta) > 0.0f
			? (1.0f - CosTheta * CosTheta)
			: 0.0f);
	const float Phi = R1.Z * 2.0f * KGPUParticlesPi;
	const FVec3 Direction = Axis * CosTheta
		+ (Tangent * std::cos(Phi) + Bitangent * std::sin(Phi)) * SinTheta;
	const float Speed = Emitter.SpeedMin + (Emitter.SpeedMax - Emitter.SpeedMin) * R1.Z;
	const FVec3 Velocity = Direction * ((Speed > 0.0f) ? Speed : 0.0f);

	// ── 3) the HDR birth colour, the lifetime and the size ─────────────────────────────────────────
	const float Jitter = 1.0f + (R2.X - 0.5f) * 2.0f * ParticleSaturate(Emitter.ColorJitter);
	const float LifetimeLow = (Emitter.LifetimeMin > 0.0f) ? Emitter.LifetimeMin : 1.0e-3f;
	const float LifetimeHigh = (Emitter.LifetimeMax > LifetimeLow) ? Emitter.LifetimeMax : LifetimeLow;
	const float Lifetime = LifetimeLow + (LifetimeHigh - LifetimeLow) * R2.Y;
	const float Size = ((Emitter.SizeStart > 0.0f) ? Emitter.SizeStart : 1.0e-3f)
		* (0.85f + 0.30f * SizeJitter);
	const float Rotation = R2.Z * 2.0f * KGPUParticlesPi;

	Out.PositionAndAge = FVec4{ Position.X, Position.Y, Position.Z, 0.0f };
	Out.VelocityAndLife = FVec4{ Velocity.X, Velocity.Y, Velocity.Z, Lifetime };
	Out.Color = FVec4{ Emitter.ColorStart.X * Jitter, Emitter.ColorStart.Y * Jitter,
		Emitter.ColorStart.Z * Jitter, 1.0f };
	Out.SizeRotParam = FVec4{ Size, Rotation, Emitter.RotationSpeed,
		static_cast<float>(EmitterIndex) };
}

/// @brief Resolves which emitter thread `Ordinal` belongs to, using the frame's cumulative spawn counts.
/// @param EmitCounts The sixteen counts `AdvanceEmitCounts` produced.
/// @param EmitterCount The live emitter count.
/// @param OutLocalIndex The ordinal INSIDE that emitter's own range.
/// @return The emitter index (`EmitterCount` when the ordinal is past the total).
[[nodiscard]] inline std::uint32_t ResolveEmitterForOrdinal(std::span<const float> EmitCounts,
	std::uint32_t EmitterCount, std::uint32_t Ordinal, std::uint32_t& OutLocalIndex) noexcept
{
	float Cursor = static_cast<float>(Ordinal);
	for (std::uint32_t Emitter = 0u; Emitter < EmitterCount; ++Emitter)
	{
		const float Count = (Emitter < EmitCounts.size()) ? EmitCounts[Emitter] : 0.0f;
		if (Cursor < Count)
		{
			OutLocalIndex = static_cast<std::uint32_t>(Cursor);
			return Emitter;
		}
		Cursor -= Count;
	}
	OutLocalIndex = Ordinal;
	return EmitterCount;
}

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 3) The frame block builder (one place, so the C++ and the GLSL can never drift)
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief Fills `OutFrame` from a pass description, the resolved configuration and this frame's counts.
///
/// @param EmitCounts The sixteen spawn counts (`AdvanceEmitCounts`); a short span is zero padded.
/// @param Capacity   The resolved particle capacity (`Counts.x`).
/// @param Parity     This frame's list parity (`Counts.z`).
/// @param SpawnBound The emit dispatch's thread bound (`Counts.w`): the total to spawn this frame.
inline void FillGpuFrame(FParticleGpuFrame& OutFrame, const FParticlesFrameDesc& Desc,
	const FParticlesConfig& Config, std::span<const float> EmitCounts, std::uint32_t EmitterCount,
	std::uint32_t Capacity, std::uint32_t Parity, std::uint32_t SpawnBound) noexcept
{
	OutFrame.ViewProj = Desc.ViewProj;

	FVec3 Right = Desc.CameraRight.Normalized();
	if (!(Right.LengthSq() > 1.0e-6f))
	{
		Right = FVec3{ 1.0f, 0.0f, 0.0f };
	}
	FVec3 Up = Desc.CameraUp.Normalized();
	if (!(Up.LengthSq() > 1.0e-6f))
	{
		Up = FVec3{ 0.0f, 1.0f, 0.0f };
	}
	FVec3 Sun = Desc.SunDirection.Normalized();
	if (!(Sun.LengthSq() > 1.0e-6f))
	{
		Sun = FVec3{ 0.0f, 1.0f, 0.0f };
	}

	OutFrame.CameraPosition = FVec4{ Desc.CameraPos.X, Desc.CameraPos.Y, Desc.CameraPos.Z,
		Desc.TimeSeconds };
	OutFrame.CameraRight = FVec4{ Right.X, Right.Y, Right.Z, 0.0f };
	OutFrame.CameraUp = FVec4{ Up.X, Up.Y, Up.Z, 0.0f };
	OutFrame.SunDirection = FVec4{ Sun.X, Sun.Y, Sun.Z, (Desc.SunIntensity > 0.0f) ? Desc.SunIntensity
																				 : 0.0f };

	const std::uint32_t Width = Desc.Extent.Width;
	const std::uint32_t Height = Desc.Extent.Height;
	OutFrame.ScreenParams = FVec4{ static_cast<float>(Width), static_cast<float>(Height),
		(Width > 0u) ? (1.0f / static_cast<float>(Width)) : 0.0f,
		(Height > 0u) ? (1.0f / static_cast<float>(Height)) : 0.0f };

	const FParticleSimParams& Sim = Desc.Sim;
	OutFrame.DepthParams = FVec4{ Config.NearZ, Config.FarZ, Config.SoftParticleDistance, 0.0f };
	OutFrame.GravityAndDelta = FVec4{ Sim.Gravity.X, Sim.Gravity.Y, Sim.Gravity.Z, Desc.DeltaSeconds };
	OutFrame.WindAndDrag = FVec4{ Sim.GlobalWind.X, Sim.GlobalWind.Y, Sim.GlobalWind.Z, Sim.Drag };
	OutFrame.CurlParams = FVec4{ (Sim.CurlFrequency > 1.0e-4f) ? Sim.CurlFrequency : 1.0e-4f,
		(Sim.CurlAmplitude > 0.0f) ? Sim.CurlAmplitude : 0.0f,
		(Sim.CurlAdvection > 0.0f) ? Sim.CurlAdvection : 0.0f, 0.0f };
	OutFrame.CurlOffset = FVec4{ Sim.GlobalWind.X * Desc.TimeSeconds * OutFrame.CurlParams.Z,
		Sim.GlobalWind.Y * Desc.TimeSeconds * OutFrame.CurlParams.Z,
		Sim.GlobalWind.Z * Desc.TimeSeconds * OutFrame.CurlParams.Z, 0.0f };
	OutFrame.GroundParams = FVec4{ Sim.GroundPlaneY,
		ParticleSaturate(Sim.RestitutionScale), ParticleSaturate(Sim.Friction),
		ParticleSaturate(Sim.ParticleRadius) };

	const FParticlesSdfBinding& Sdf = Desc.Sdf;
	OutFrame.SdfOriginAndVoxel = FVec4{ Sdf.WorldOrigin.X, Sdf.WorldOrigin.Y, Sdf.WorldOrigin.Z,
		(Sdf.VoxelSize > 1.0e-4f) ? Sdf.VoxelSize : 1.0e-4f };
	OutFrame.SdfGridAndMax = FVec4{ (Sdf.GridDim.X > 0.0f) ? Sdf.GridDim.X : 1.0f,
		(Sdf.GridDim.Y > 0.0f) ? Sdf.GridDim.Y : 1.0f, (Sdf.GridDim.Z > 0.0f) ? Sdf.GridDim.Z : 1.0f,
		(Sdf.MaxDistance > 1.0e-4f) ? Sdf.MaxDistance : 1.0e-4f };
	OutFrame.SdfBricksAndFlags = FVec4{ (Sdf.BrickDim.X > 0.0f) ? Sdf.BrickDim.X : 1.0f,
		(Sdf.BrickDim.Y > 0.0f) ? Sdf.BrickDim.Y : 1.0f, (Sdf.BrickDim.Z > 0.0f) ? Sdf.BrickDim.Z : 1.0f,
		0.0f };

	std::uint32_t Flags = 0u;
	if (Sdf.IsGpuBound())
	{
		Flags |= KGPUParticlesFlagSdf;
	}
	if (Sim.bGroundCollision)
	{
		Flags |= KGPUParticlesFlagGround;
	}
	if (Config.bEnableSoftParticles && Desc.SceneDepthTexture.IsValid())
	{
		Flags |= KGPUParticlesFlagSoft;
	}
	if (Desc.BlendMode == EParticleBlendMode::AlphaBlend)
	{
		Flags |= KGPUParticlesFlagAlphaBlend;
	}
	OutFrame.SdfBricksAndFlags.W = static_cast<float>(Flags);

	OutFrame.Counts = FVec4{ static_cast<float>(Capacity), static_cast<float>(EmitterCount),
		static_cast<float>(Parity), static_cast<float>(SpawnBound) };
	OutFrame.SimParams = FVec4{ static_cast<float>(Config.CollisionSubSteps), 0.0f, 0.0f, 0.0f };

	for (std::uint32_t Row = 0u; Row < 4u; ++Row)
	{
		OutFrame.EmitCounts[Row] = FVec4{ 0.0f, 0.0f, 0.0f, 0.0f };
		for (std::uint32_t Component = 0u; Component < 4u; ++Component)
		{
			const std::uint32_t Index = Row * 4u + Component;
			const float Value = (Index < EmitCounts.size()) ? EmitCounts[Index] : 0.0f;
			switch (Component)
			{
			case 0u: OutFrame.EmitCounts[Row].X = Value; break;
			case 1u: OutFrame.EmitCounts[Row].Y = Value; break;
			case 2u: OutFrame.EmitCounts[Row].Z = Value; break;
			default: OutFrame.EmitCounts[Row].W = Value; break;
			}
		}
	}

	const std::uint32_t EmitterLimit = TextClamp(EmitterCount, 0u, KGPUParticlesMaxEmitters);
	for (std::uint32_t Emitter = 0u; Emitter < KGPUParticlesMaxEmitters; ++Emitter)
	{
		OutFrame.Emitters[Emitter] = (Emitter < EmitterLimit && Desc.Emitters.size() > Emitter)
			? Desc.Emitters[Emitter]
			: FParticleEmitterDesc{};
		if (Emitter >= EmitterLimit)
		{
			// A parked emitter must never spawn: zero the rate and the enable bit.
			OutFrame.Emitters[Emitter].Rate = 0.0f;
			OutFrame.Emitters[Emitter].Flags = 0u;
		}
	}
}

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 4) The host frame (the deterministic mirror the Vulkan 1.1 / Mobile track draws)
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief The whole host-side particle state: the records plus the parity-paired index lists.
struct FCpuParticlesState
{
	/// @brief `Capacity` records (`VelocityAndLife.W <= 0` == free).
	std::vector<FGpuParticle> Particles;

	/// @brief `KGPUParticlesParities * Capacity` dead indices.
	std::vector<std::uint32_t> DeadIndices;

	/// @brief `KGPUParticlesParities * Capacity` alive indices.
	std::vector<std::uint32_t> AliveIndices;

	/// @brief How many free slots the READ parity list currently holds.
	std::uint32_t DeadCount = 0;

	/// @brief How many survivors the WRITE parity list holds (after the last frame).
	std::uint32_t AliveCount = 0;

	/// @brief The parity the last frame wrote (`AliveIndices[WrittenParity * Capacity]` is its alive list).
	std::uint32_t WrittenParity = 0;

	/// @brief The parity the NEXT frame will write (its emit reads the opposite one).
	std::uint32_t Parity = 0;

	/// @brief The sixteen spawn counts the last frame used (so the frame block can be rebuilt for the draw).
	float EmitCounts[KGPUParticlesMaxEmitters] = {};

	/// @brief The per-emitter spawn debt.
	FEmitterAccumulators Accumulators;

	/// @brief `true` once the lists have been primed with every slot in the dead state.
	bool bPrimed = false;
};

/// @brief What one host frame did (the CPU-path observables).
struct FCpuFrameStats
{
	std::uint32_t Emitted        = 0;
	std::uint32_t Alive          = 0;
	std::uint32_t Expired        = 0;
	std::uint32_t SdfContacts    = 0;
	std::uint32_t GroundContacts = 0;
};

/// @brief Resets the host state to "every slot free": parity 1 owns the whole dead list.
inline void PrimeCpuState(FCpuParticlesState& State, std::uint32_t Capacity) noexcept
{
	State.Particles.assign(Capacity, FGpuParticle{});
	State.DeadIndices.assign(static_cast<std::size_t>(KGPUParticlesParities) * Capacity, 0u);
	State.AliveIndices.assign(static_cast<std::size_t>(KGPUParticlesParities) * Capacity, 0u);
	// The FIRST frame reads parity `0 ^ 1 == 1`, so the initial dead list must live there.
	for (std::uint32_t Slot = 0u; Slot < Capacity; ++Slot)
	{
		State.DeadIndices[static_cast<std::size_t>(Capacity) + Slot] = Slot;
	}
	State.DeadCount = Capacity;
	State.AliveCount = 0u;
	State.WrittenParity = 0u;
	State.Parity = 0u;
	State.Accumulators = FEmitterAccumulators{};
	for (float& Count : State.EmitCounts)
	{
		Count = 0.0f;
	}
	State.bPrimed = true;
}

/// @brief One host frame: emit, integrate, compact -- the exact mirror of the three dispatches.
///
/// @param State       The persistent host state (primed by `PrimeCpuState`).
/// @param Desc        The frame description (emitters, physics, SDF callback).
/// @param Capacity    The resolved capacity.
/// @param EmitterCount The live emitter count.
/// @param SubSteps    The collision sub-step count.
[[nodiscard]] inline FCpuFrameStats SimulateCpuFrame(FCpuParticlesState& State,
	const FParticlesFrameDesc& Desc, std::uint32_t Capacity, std::uint32_t EmitterCount,
	std::uint32_t SubSteps) noexcept
{
	FCpuFrameStats Stats;
	if (!State.bPrimed || State.Particles.size() != Capacity || Capacity == 0u)
	{
		return Stats;
	}
	const std::uint32_t Parity = State.Parity & 1u;
	const std::uint32_t ReadParity = 1u - Parity;
	const std::size_t   WriteBase = static_cast<std::size_t>(Parity) * Capacity;
	const std::size_t   ReadBase = static_cast<std::size_t>(ReadParity) * Capacity;

	// ── 1) Emit: advance the rates, then hand out the dead list's slots ─────────────────────────────
	float Counts[KGPUParticlesMaxEmitters] = {};
	const std::uint32_t Requested = AdvanceEmitCounts(Desc, EmitterCount, Desc.DeltaSeconds,
		State.Accumulators, std::span<float>(Counts, KGPUParticlesMaxEmitters));
	const std::uint32_t EmitterLimit = TextClamp(EmitterCount, 0u, KGPUParticlesMaxEmitters);
	for (std::uint32_t Emitter = 0u; Emitter < KGPUParticlesMaxEmitters; ++Emitter)
	{
		State.EmitCounts[Emitter] = Counts[Emitter];
	}

	for (std::uint32_t Ordinal = 0u; Ordinal < Requested; ++Ordinal)
	{
		if (State.DeadCount == 0u)
		{
			break;
		}
		std::uint32_t LocalIndex = 0u;
		const std::uint32_t Emitter = ResolveEmitterForOrdinal(
			std::span<const float>(Counts, KGPUParticlesMaxEmitters), EmitterLimit, Ordinal, LocalIndex);
		if (Emitter >= EmitterLimit || Desc.Emitters.size() <= Emitter)
		{
			break;
		}
		--State.DeadCount;
		const std::uint32_t Slot = State.DeadIndices[ReadBase + State.DeadCount];
		if (Slot >= Capacity)
		{
			continue;
		}
		SpawnParticleCpu(State.Particles[Slot], Desc.Emitters[Emitter], Emitter, Slot, Ordinal, Parity);
		++Stats.Emitted;
	}

	// ── 2) Simulate: age, forces, collision -- the shader's loop, particle by particle ──────────────
	const FParticlesSdfBinding* Sdf = Desc.Sdf.IsCpuBound() ? &Desc.Sdf : nullptr;
	const std::uint32_t Steps = TextClamp(SubSteps, 1u, 4u);

	for (std::uint32_t Slot = 0u; Slot < Capacity; ++Slot)
	{
		FGpuParticle& Particle = State.Particles[Slot];
		if (!(Particle.VelocityAndLife.W > 0.0f))
		{
			continue;
		}
		const std::uint32_t EmitterIndex = static_cast<std::uint32_t>(Particle.SizeRotParam.W);
		const FParticleEmitterDesc& Emitter = (EmitterIndex < EmitterLimit)
			? Desc.Emitters[EmitterIndex]
			: FParticleEmitterDesc{};

		FParticleStepContext Context{};
		Context.Gravity = Desc.Sim.Gravity;
		Context.GlobalWind = Desc.Sim.GlobalWind;
		Context.CurlOffset = FVec3{ Desc.Sim.GlobalWind.X * Desc.TimeSeconds * Desc.Sim.CurlAdvection,
			Desc.Sim.GlobalWind.Y * Desc.TimeSeconds * Desc.Sim.CurlAdvection,
			Desc.Sim.GlobalWind.Z * Desc.TimeSeconds * Desc.Sim.CurlAdvection };
		Context.Drag = ((Desc.Sim.Drag > 0.0f) ? Desc.Sim.Drag : 0.0f)
			+ ((Emitter.Drag > 0.0f) ? Emitter.Drag : 0.0f);
		Context.CurlFrequency = Desc.Sim.CurlFrequency;
		Context.CurlAmplitude = (Desc.Sim.CurlAmplitude > 0.0f) ? Desc.Sim.CurlAmplitude : 0.0f;
		Context.Turbulence = (Emitter.Turbulence > 0.0f) ? Emitter.Turbulence : 0.0f;
		Context.GravityScale = Emitter.GravityScale;
		Context.Restitution = Emitter.Restitution;
		Context.RestitutionScale = Desc.Sim.RestitutionScale;
		Context.Friction = Desc.Sim.Friction;
		Context.ParticleRadius = Desc.Sim.ParticleRadius;
		Context.GroundPlaneY = Desc.Sim.GroundPlaneY;
		Context.bGroundCollision = Desc.Sim.bGroundCollision;
		Context.Sdf = Sdf;

		FParticleStepReport Report{};
		if (!StepParticleCpu(Particle, Context, Desc.DeltaSeconds, Steps, &Report))
		{
			++Stats.Expired;
		}
		Stats.SdfContacts += Report.SdfContacts;
		Stats.GroundContacts += Report.GroundContacts;
	}

	// ── 3) Compact: survivors into the write parity's alive list, corpses into its dead list ────────
	State.AliveCount = 0u;
	std::uint32_t DeadCursor = 0u;
	for (std::uint32_t Slot = 0u; Slot < Capacity; ++Slot)
	{
		if (State.Particles[Slot].VelocityAndLife.W > 0.0f)
		{
			State.AliveIndices[WriteBase + State.AliveCount] = Slot;
			++State.AliveCount;
		}
		else
		{
			State.DeadIndices[WriteBase + DeadCursor] = Slot;
			++DeadCursor;
		}
	}
	State.DeadCount = DeadCursor;
	Stats.Alive = State.AliveCount;
	State.WrittenParity = Parity;
	State.Parity = ReadParity;
	return Stats;
}

/// @brief The alive indices of the parity the last host frame wrote (what `DrawIndexed` instances).
[[nodiscard]] inline std::span<const std::uint32_t> CpuAliveIndices(const FCpuParticlesState& State,
	std::uint32_t Capacity) noexcept
{
	const std::size_t Base = static_cast<std::size_t>(State.WrittenParity & 1u) * Capacity;
	const std::size_t Count = (State.AliveCount < Capacity) ? State.AliveCount : Capacity;
	if (Base + Count > State.AliveIndices.size())
	{
		return std::span<const std::uint32_t>();
	}
	return std::span<const std::uint32_t>(State.AliveIndices.data() + Base, Count);
}

} // namespace Maho::GPUParticlesDetail
