/// @file
/// @brief Maho VFX: a declarative, modular emitter-stack particle and ribbon simulator behind the
///        anonymous `IVfxService`.
///
/// **This is not a Niagara script graph compiler.** There is no node graph to compile, no bytecode and
/// no user-authored expression: a system is a flat array of emitter descriptors, each a fixed struct of
/// physics constants, and the simulator is one loop per emitter. What that buys is the thing a GPU
/// particle system actually needs -- the simulation is fully deterministic and inspectable on the CPU,
/// so it can be golden-tested, replayed from a seed and diffed frame by frame.
///
/// Design red lines (each is a build-level guarantee):
///   - **Zero third-party.** No OpenImageDenoise, no Effekseer, no PopcornFX: the field is one curl of
///     a sinusoid, the collision is one callback, the output is three borrowed arrays (sprites, ribbon
///     vertices and mesh instances -- the last one appended by Wave 2B).
///   - **Deterministic from a seed.** Every random draw is SplitMix32 over a per-particle state. Two
///     systems spawned with the same seed, the same system id and the same tick sequence produce
///     bit-identical particle positions -- which is what makes a VFX regression test possible at all.
///   - **CPU simulation, GPU-shaped output.** `BuildRenderBatch` exports plain SoA-ready arrays
///     (sprites, ribbon vertices, mesh instances) that an indirect draw consumes directly; nothing here
///     knows what a command buffer is. The Compute-side twin of that export lives in
///     `VFX/VfxGpuPipeline.h` (header-only, zero `.lib`, so this DLL never links `RHI` / `Render`).
///   - **Every classification enum and field ends in `Type`.**
#pragma once

#include <Core/Module/ServiceRegistry.h>
#include <Math/IMath.h>

#include <cstddef>
#include <cstdint>
#include <span>
#include <type_traits>

namespace Maho
{

// =============================================================================================
// 0. Bounds and the deterministic random stream
// =============================================================================================

/// @brief Hard cap on one emitter's pool. A descriptor above this is clamped, never resized lazily.
inline constexpr std::uint32_t KVfxMaxParticlesPerEmitter = 16384u;
/// @brief Hard cap on the emitters of one system (a stack, not a graph -- it stays a flat array).
inline constexpr std::uint32_t KVfxMaxEmittersPerSystem = 32u;
/// @brief Hard cap on live instances; a spawn beyond it is refused, not queued.
inline constexpr std::uint32_t KVfxMaxLiveInstances = 256u;
/// @brief Spatial frequency of the curl-noise field, in `1/metre`.
inline constexpr float KVfxCurlFrequency = 1.5f;
/// @brief Smallest radius a colliding particle may use, so a zero size cannot divide by zero.
inline constexpr float KVfxMinCollisionRadius = 1.0e-3f;

/// @brief SplitMix32: the single random primitive of this plugin.
///
/// It is deliberately exposed: a test that wants to prove "the same seed produces the same spawn
/// directions" can reproduce the stream without duplicating the mixing constants.
[[nodiscard]] inline std::uint32_t VfxSplitMix32(std::uint32_t& State) noexcept
{
	State += 0x9E3779B9u;
	std::uint32_t Value = State;
	Value ^= Value >> 16u;
	Value *= 0x21F0AAADu;
	Value ^= Value >> 15u;
	Value *= 0x735A2D97u;
	Value ^= Value >> 15u;
	return Value;
}

/// @brief One uniform float in `[0, 1)` from the stream (24 significant bits, exact in `float`).
[[nodiscard]] inline float VfxRandomUnit(std::uint32_t& State) noexcept
{
	return static_cast<float>(VfxSplitMix32(State) >> 8u) * (1.0f / 16777216.0f);
}

/// @brief One uniform float in `[Min, Max)` from the stream.
[[nodiscard]] inline float VfxRandomRange(std::uint32_t& State, float Min, float Max) noexcept
{
	return Min + (Max - Min) * VfxRandomUnit(State);
}

// =============================================================================================
// 1. Emitter description (the whole "module stack")
// =============================================================================================

/// @brief How an emitter's particles are presented.
///
/// `MeshParticle` was APPENDED by Wave 2B (task W2B.3) for mesh debris / falling leaves / glass shards:
/// the emitter exports one `FVfxMeshInstance` per live particle instead of a billboard, so a renderer
/// instances a real mesh through the same indirect draw path. `Count` therefore moved from `2` to `3`,
/// while the two PRE-EXISTING enumerator values stay frozen at `0` and `1` (a serialised asset that
/// stored "1 == Ribbon" keeps meaning Ribbon).
enum class EVfxRenderType : std::uint8_t
{
	SpriteBillboard = 0, ///< one camera-facing quad per particle
	Ribbon          = 1, ///< a quad strip through the particle chain
	MeshParticle    = 2, ///< one instanced MESH per particle (`FVfxMeshInstance`)
	Count           = 3,
};

/// @brief The Wave 2B plan's spelling of `EVfxRenderType`.
///
/// An ALIAS, never a second enum: two enums would make `EVfxRenderType::Ribbon != EVfxRendererType::Ribbon`
/// and force every consumer to translate between two render lists. One type keeps the two spellings
/// interchangeable, which is what "backward-compatible append" has to mean at a type level.
using EVfxRendererType = EVfxRenderType;

/// @brief How an emitter's exported instances are ordered for alpha blending.
///
/// Appended by Wave 2B (task W2B.3). `None` is the historical behaviour (spawn/pool order) and is what
/// every pre-existing emitter keeps, because it is the enum's zero value.
enum class EVfxSortModeType : std::uint8_t
{
	None         = 0, ///< pool order -- deterministic, and the caller owns any later sorting
	ViewDepth    = 1, ///< far-to-near along the camera forward axis, `dot(P - CamPos, CamDir)`
	ViewDistance = 2, ///< far-to-near by Euclidean distance, `length(P - CamPos)`
	Count        = 3,
};

/// @brief One emitter of a system: spawn, integrate, shade. No nesting, no per-emitter graph.
struct FVfxEmitterDesc
{
	std::uint32_t EmitterId = 0;
	EVfxRenderType RenderType = EVfxRenderType::SpriteBillboard;

	std::uint32_t MaxParticles     = 256u;
	float         SpawnRatePerSec  = 32.0f;
	/// @brief Particles emitted as one burst at t = 0 (and again on every loop restart).
	std::uint32_t BurstCount       = 0u;

	float LifetimeMin = 0.6f;
	float LifetimeMax = 1.2f;

	float InitialSpeedMin = 1.5f;
	float InitialSpeedMax = 3.0f;
	/// @brief Half-angle of the spawn cone around `+Y` (radians).
	float ConeHalfAngleRad = 0.35f;

	/// @brief Constant acceleration (m/s^2). Gravity is `{0, -9.81, 0}` for a world-space effect.
	FVec3 Gravity{ 0.0f, -9.81f, 0.0f };
	/// @brief Linear drag coefficient (1/s); integrated as `v /= (1 + Drag*dt)`, which never explodes.
	float Drag = 0.5f;
	/// @brief Strength of the divergence-free curl-noise acceleration (m/s^2).
	float CurlNoiseStrength = 0.0f;

	float SizeStart = 0.25f;
	float SizeEnd   = 0.0f;
	FVec4 ColorStart{ 1.0f, 1.0f, 1.0f, 1.0f };
	FVec4 ColorEnd{ 1.0f, 1.0f, 1.0f, 0.0f };

	/// @brief When true and a sample callback is supplied, particles push out of the SDF surface.
	bool  bCollideWithSdf = false;
	/// @brief Bounce energy kept on a collision (0 = stop dead, 1 = perfectly elastic).
	float Restitution     = 0.3f;

	/// @brief 64-bit material identity, split so the struct stays a plain value type.
	std::uint32_t MaterialGuidLo = 0;
	std::uint32_t MaterialGuidHi = 0;

	/// @brief Soft-particle depth fade distance in metres (`0` = hard-edged, the pre-Wave-2B behaviour).
	///
	/// A particle whose linear view depth is within this distance IN FRONT of the scene depth fades its
	/// alpha to zero, so a spark that meets a wall dissolves into it instead of drawing a visible
	/// intersection line. `KVfxSoftParticleFragmentGlsl` (in `VFX/VfxGpuPipeline.h`) is the standard
	/// fragment-side implementation of exactly this contract.
	float SoftParticleDepthFadeDistance = 0.0f;

	/// @brief Sort order of this emitter's exported instances (`None` keeps the deterministic pool order).
	EVfxSortModeType SortMode = EVfxSortModeType::None;

	/// @brief Mesh identity for `RenderType == MeshParticle` (opaque to this plugin; copied verbatim).
	std::uint32_t MeshId = 0;

	/// @brief Uniform scale applied to every exported mesh instance of this emitter.
	float MeshScale = 1.0f;

	[[nodiscard]] bool IsValid() const noexcept
	{
		return MaxParticles > 0u
			&& LifetimeMin > 0.0f && LifetimeMax >= LifetimeMin
			&& InitialSpeedMax >= InitialSpeedMin
			&& ConeHalfAngleRad >= 0.0f && ConeHalfAngleRad <= KPi
			&& Drag >= 0.0f
			&& SpawnRatePerSec >= 0.0f
			// Wave 2B (W2B.3) appends: the three new fields are validated like every other one, so an
			// out-of-range enum cast (a corrupt asset) is refused at registration instead of at frame 900.
			&& SoftParticleDepthFadeDistance >= 0.0f
			&& MeshScale > 0.0f
			&& static_cast<std::uint8_t>(RenderType)
				< static_cast<std::uint8_t>(EVfxRenderType::Count)
			&& static_cast<std::uint8_t>(SortMode)
				< static_cast<std::uint8_t>(EVfxSortModeType::Count);
	}
};

/// @brief A whole system: a flat emitter array plus a lifetime policy.
struct FVfxSystemDesc
{
	std::uint32_t SystemId = 0;
	std::span<const FVfxEmitterDesc> Emitters{};
	/// @brief How long the system keeps spawning. `0` means "forever, until despawned".
	float DurationSeconds = 0.0f;
	/// @brief When true the system restarts (and re-bursts) instead of expiring.
	bool  bLooping = false;

	[[nodiscard]] bool IsValid() const noexcept
	{
		if (Emitters.empty() || Emitters.size() > KVfxMaxEmittersPerSystem)
		{
			return false;
		}
		for (const FVfxEmitterDesc& Emitter : Emitters)
		{
			if (!Emitter.IsValid())
			{
				return false;
			}
		}
		return DurationSeconds >= 0.0f;
	}
};

// =============================================================================================
// 2. SDF collision callback
// =============================================================================================

/// @brief Signed-distance probe: writes the outward surface normal and returns the signed distance.
///
/// Negative is inside the surface. A plain C function pointer keeps the simulator free of any physics,
/// voxel or terrain dependency -- a caller can answer with a sphere, a plane or a whole baked SDF.
using FVfxSdfSampleFn = float (*)(void* UserData, const FVec3& WorldPos, FVec3& OutNormal);

// =============================================================================================
// 3. Instances and render output
// =============================================================================================

/// @brief 8-byte generational handle to one live system instance.
struct FVfxInstanceHandle
{
	std::uint32_t Index      = 0;
	std::uint32_t Generation = 0;

	[[nodiscard]] constexpr bool IsValid() const noexcept { return Index != 0u && Generation != 0u; }
	[[nodiscard]] constexpr bool operator==(const FVfxInstanceHandle&) const noexcept = default;
};

/// @brief One billboard sprite instance, ready for an indirect draw (16 + 4 + 16 bytes).
struct FVfxSpriteInstance
{
	FVec3 Position{ 0.0f, 0.0f, 0.0f };
	float Size = 0.0f;
	FVec4 Color{ 1.0f, 1.0f, 1.0f, 1.0f };
};

/// @brief One ribbon vertex. The strip is emitted in pairs, so vertex `2i` / `2i+1` form a segment.
struct FVfxRibbonVertex
{
	FVec3 Position{ 0.0f, 0.0f, 0.0f };
	FVec4 Color{ 1.0f, 1.0f, 1.0f, 1.0f };
	/// @brief NORMALISED CUMULATIVE ARC LENGTH along the trail: `0` at the head, `1` at the tail.
	///
	/// Wave 2B (W2B.3) replaced the spawn-ORDINAL parameterisation with a true arc-length one. The old
	/// form (`index / (count - 1)`) stretched the texture wherever the trail's speed changed: two samples
	/// 2 m apart and two samples 2 cm apart both received one U step, so a fast-moving emitter smeared
	/// its trail. With arc length the U step between consecutive samples is
	/// `distance / totalLength`, which is exactly what a scrolling trail texture needs -- the texture
	/// occupies a constant number of METRES of trail instead of a constant number of samples.
	///
	/// The value is still normalised into `[0, 1]` (a degenerate zero-length trail reports evenly spaced
	/// samples), so every consumer of the pre-Wave-2B contract keeps working.
	float U = 0.0f;
};

/// @brief One mesh-particle instance: a real mesh (debris / leaf / shard) instead of a billboard.
///
/// 64 bytes, and deliberately the SAME size as `FGpuVfxParticle`, so a GPU renderer can copy a compacted
/// particle record into the instance stream without a repack pass. Every field is a plain value: the
/// exporter copies `MeshId` / `MeshScale` from the emitter and the transform from the live particle.
struct FVfxMeshInstance
{
	FVec3 Position{ 0.0f, 0.0f, 0.0f };          ///< 0  world-space instance origin
	float Scale = 1.0f;                         ///< 12 uniform scale (`Emitter.MeshScale` x size ratio)
	FVec4 Rotation{ 0.0f, 0.0f, 0.0f, 1.0f };   ///< 16 unit quaternion `xyz = axis * sin`, `w = cos`
	FVec4 Color{ 1.0f, 1.0f, 1.0f, 1.0f };      ///< 32 RGBA tint (already age-lerped)
	std::uint32_t MeshId = 0;                   ///< 48 opaque mesh identity (`Emitter.MeshId`)
	float AgeFraction = 0.0f;                   ///< 52 `0` at spawn, `1` at death
	std::uint32_t Reserved = 0;                 ///< 56 keeps the record 64 B and 16-B aligned
	float SoftParticleDepthFadeDistance = 0.0f; ///< 60 metres; `0` = hard edge
};

/// @brief The exported frame: three borrowed arrays plus their live counts.
///
/// The spans point into the service's own scratch storage and stay valid until the next `Tick` or
/// `BuildRenderBatch`. Every field is a count-first pair so a consumer can size an indirect draw
/// without touching the spans.
struct FVfxRenderBatch
{
	std::span<FVfxSpriteInstance> Sprites{};
	std::uint32_t                 NumSprites = 0;

	std::span<FVfxRibbonVertex> RibbonVertices{};
	std::uint32_t               NumRibbonVertices = 0;

	std::uint32_t NumLiveParticles = 0;
	std::uint32_t NumInstances     = 0;

	/// @brief Mesh-particle instances (Wave 2B / W2B.3), one per live particle of a `MeshParticle`
	///        emitter. `NumMeshInstances == 0` for a sprite / ribbon-only system.
	std::span<FVfxMeshInstance> MeshInstances{};
	std::uint32_t               NumMeshInstances = 0;
};

/// @brief Per-service telemetry.
struct FVfxStats
{
	std::uint32_t NumLiveInstances   = 0;
	std::uint32_t NumLiveParticles   = 0;
	std::uint32_t NumParticlesSpawned = 0;
	std::uint32_t NumCollisions       = 0;
	std::uint32_t NumRejectedSpawns   = 0;
	std::uint32_t NumTicks            = 0;
	float         LastTickSeconds     = 0.0f;
};

// =============================================================================================
// 3b. The GPU compute ABI (Wave 2B / task W2B.3)
// =============================================================================================
//
// These three records are the CROSS CPU/GPU contract of the Niagara-style compute pipeline in
// `VFX/VfxGpuPipeline.h`. They live HERE (and not in that header) for one reason: the layout is part of
// the plugin's public ABI, so a DCC-side baker, a culling pass or a test can allocate and inspect the
// same bytes without pulling in `RHI`/`Render`. `VfxGpuPipeline.h` then static_asserts that each record
// matches the GLSL block it uploads (std430 stride / std140 offsets) and that the indirect record is
// bit-identical to `FRHIDrawIndexedIndirectCommand`.
//
// This header still links NOTHING (that is the `VFX.dll` red line): every type below is a plain POD.
//
// The ONE uniform block of the pipeline (`VfxEmitterBlock as Emitter`, mirrored by
// `FGpuVfxEmitterUniform`) is NOT declared by hand any more -- not here, not in the GLSL. Its field
// list, its std140 offsets and its byte size live in ONE declarative file,
// `Public/VFX/Shaders/Blocks/VfxEmitter.block`, and `maho_generate_ubo_layout`
// (`cmake/MahoUboLayout.cmake`) turns that file into `<build>/.../GeneratedUboLayout/
// VfxEmitter.generated.h` at BUILD time, from ONE std140 pass, emitting
//   `KVfxEmitterOffset_<Field>` / `KVfxEmitterSpan_<Field>` / `KVfxEmitterBlockBytes`  (C++ side)
//   `KVfxEmitterBlockGlsl`   -- the GLSL declaration, every member carrying `layout(offset = N)`
// and the offsets in the constants and the `offset = N` in that GLSL text are the SAME numbers.
//
// The generated header carries no `#include` of its own on purpose (a standard header pulled in
// INSIDE a namespace would be namespace pollution), exactly like the `Shaders/*.glsl.h` literals, so
// the `<cstdint>` / `<cstddef>` above are what it needs. It is reached through the build-side
// `GeneratedUboLayout/` directory that `maho_generate_ubo_layout` exports on `VFX.Interfaces` -- the
// same mechanism the embedded shader literals already use, and the reason a consumer that links only
// the header-only interface target (`MahoSandbox`) resolves it out of its own `-I` list too.
//
// `VfxDetail` is the plugin's ONE `Detail` namespace: the block-marker assembler in
// `VFX/VfxGpuPipeline.h` opens the same one, so the generated constants and the splice that consumes
// `K<Prefix>BlockGlsl` are named alike and live together.
//
// The SEVEN parameter blocks of this plugin are generated here, from ONE `std430` / `std140` pass each:
//   * `VfxEmitter.block`        -- the 272 B emitter uniform block (`FGpuVfxEmitterUniform`);
//   * `VfxParticleBuffer.block` -- the particle SSBO at Set 0 binding 12, INCLUDING its 64 B record
//                                 (`struct VfxParticle` / `FGpuVfxParticle`) and its array stride;
//   * `VfxAliveIndexBuffer.block` / `VfxAliveCountBuffer.block` / `VfxSortKeyBuffer.block` /
//     `VfxSortedIndexBuffer.block` / `VfxDrawArgsBuffer.block` -- the other five Set 0 storage buffers
//     (bindings 13 .. 17); each contributes its `K<Prefix>Binding` / `K<Prefix>Set`, which
//     `VFX/VfxGpuPipeline.h` derives its bind slots from;
//   * `VfxSortPassBlock.block` -- the 16 B sort-stage push constant (`FGpuVfxSortPass`).
// Every one of them is reached from THIS header because it is the plugin's public ABI: a consumer that
// links only `VFX.Interfaces` resolves the generated headers out of its own `-I` list, through the
// build-side directory `maho_generate_ubo_layout` exports (exactly like the `Shaders/*.glsl.h` literals).
namespace VfxDetail
{
#include "VfxEmitter.generated.h"
#include "VfxParticleBuffer.generated.h"
#include "VfxAliveIndexBuffer.generated.h"
#include "VfxAliveCountBuffer.generated.h"
#include "VfxSortKeyBuffer.generated.h"
#include "VfxSortedIndexBuffer.generated.h"
#include "VfxDrawArgsBuffer.generated.h"
#include "VfxSortPassBlock.generated.h"
} // namespace VfxDetail

/// @brief One particle in the GPU simulation buffer: 64 B, four `vec4`s, std430-friendly.
///
/// The field groups are the four `vec4`s a GLSL `struct` reads in ONE 64-byte load, which is what makes
/// a 1,048,576-particle simulate pass bandwidth-bound instead of access-bound:
///
/// | vec4              | x | y | z | w |
/// |-------------------|---|---|---|---|
/// | `PositionAge`     | position.x | position.y | position.z | age (s) |
/// | `VelocitySize`    | velocity.x | velocity.y | velocity.z | size (m) |
/// | `Color`           | r | g | b | a |
/// | `Misc`            | lifetime (s) | rotation (rad) | seed unit `[0,1)` | alive |
///
/// @note `Age >= Lifetime` means dead, and `Alive` is the compaction's own view of the same fact, so a
///       consumer never has to re-derive liveness from the two floats. `Alive` is a FLOAT (1 = alive,
///       0 = dead) and not a bitmask, because it lands in a `vec4`'s `w`: a `uint` field would force the
///       kernel to reinterpret bits on every store for no gain.
struct alignas(16) FGpuVfxParticle
{
	FVec3         Position{ 0.0f, 0.0f, 0.0f }; ///< 0  world-space position
	float         Age = 0.0f;                   ///< 12 seconds since the particle spawned
	FVec3         Velocity{ 0.0f, 0.0f, 0.0f }; ///< 16 m/s
	float         Size = 0.0f;                  ///< 28 metres (diameter of the billboard)
	FVec4         Color{ 1.0f, 1.0f, 1.0f, 1.0f }; ///< 32 RGBA
	float         Lifetime = 0.0f;              ///< 48 seconds; `<= 0` means "never spawned"
	float         Rotation = 0.0f;              ///< 52 radians, screen-space billboard roll
	float         SeedUnit = 0.0f;              ///< 56 the particle's own `[0,1)` random draw
	float         Alive = 0.0f;                 ///< 60 `1` alive / `0` dead (`KVfxParticleAliveValue`)
};

/// @brief The "this slot is alive" value of `FGpuVfxParticle::Alive`.
inline constexpr float KVfxParticleAliveValue = 1.0f;
/// @brief The "this slot is dead" value of `FGpuVfxParticle::Alive`.
inline constexpr float KVfxParticleDeadValue = 0.0f;

/// @brief `FGpuVfxEmitterUniform::Flags` bit 0: every slot re-spawns on this dispatch (the reset pass).
///
/// This is what makes the pipeline's initial state reproducible WITHOUT a CPU upload: `RecordReset`
/// pushes the uniform with this bit set, the simulate kernel re-seeds all `ParticleCapacity` slots from
/// the seed, and no host-side particle array ever exists.
inline constexpr std::uint32_t KVfxEmitterFlagRespawnAll = 1u << 0u;

/// @brief `FGpuVfxEmitterUniform::Flags` bit 1: apply the divergence-free curl-noise acceleration.
inline constexpr std::uint32_t KVfxEmitterFlagCurlNoise = 1u << 1u;

/// @brief `FGpuVfxEmitterUniform::Flags` bit 2: the emitted quad is a two-sided billboard.
inline constexpr std::uint32_t KVfxEmitterFlagTwoSided = 1u << 2u;

/// @brief The per-emitter description the compute pipeline reads: the CPU mirror of the GPU's
///        `VfxEmitterBlock as Emitter` (`272 B`, std140).
///
/// One block drives all four dispatches (spawn/simulate, sort-key generation, bitonic sort, indirect-args
/// generation), so a frame costs ONE `CpuToGpu` memcpy and no descriptor churn.
///
/// The MEMBERS below are the only hand-written half of this declaration, and they are pinned to the
/// generated half: `Shaders/Blocks/VfxEmitter.block` is the single source of truth for the field list,
/// the order, the std140 offsets and the byte size, and every field here carries a
/// `static_assert(offsetof(...) == VfxDetail::KVfxEmitterOffset_...)` next to it (see the guard below the
/// struct). A member renamed, reordered or resized here without the `.block` moving too fails the build
/// in every translation unit that includes this header.
///
/// `SortTieBreakBits` is the number of low key bits reserved for the particle INDEX: the high
/// `32 - SortTieBreakBits` bits carry the quantised view depth. That is Niagara's
/// `SortKey |= EmitterKey` trick (`NiagaraSortKeyGen.usf`) generalised to a full 32-bit key, and it is
/// what makes the sorted key sequence STRICTLY increasing (two particles that land in the same depth
/// bucket are ordered by their -- unique -- index instead of colliding).
struct alignas(16) FGpuVfxEmitterUniform
{
	/// @brief `x` = delta seconds, `y` = elapsed seconds, `z` = curl strength, `w` = drag (1/s).
	FVec4 Timing{ 0.0f, 0.0f, 0.0f, 0.0f };
	/// @brief `x` = lifetime min, `y` = lifetime max, `z` = initial speed min, `w` = initial speed max.
	FVec4 LifetimeSpeed{ 0.6f, 1.2f, 1.5f, 3.0f };
	/// @brief `x` = size start, `y` = size end, `z` = cone half-angle (rad), `w` = restitution.
	FVec4 Shape{ 0.25f, 0.0f, 0.35f, 0.3f };
	FVec4 ColorStart{ 1.0f, 1.0f, 1.0f, 1.0f };
	FVec4 ColorEnd{ 1.0f, 1.0f, 1.0f, 0.0f };
	/// @brief `xyz` = world-space spawn origin of the emitter.
	FVec4 Origin{ 0.0f, 0.0f, 0.0f, 0.0f };
	/// @brief `xyz` = constant acceleration (m/s^2).
	FVec4 Gravity{ 0.0f, -9.81f, 0.0f, 0.0f };
	/// @brief `xyz` = camera position (world space).
	FVec4 CameraPosition{ 0.0f, 0.0f, 0.0f, 0.0f };
	/// @brief `xyz` = camera forward axis (unit; the sort interpreter normalises defensively).
	FVec4 CameraDirection{ 0.0f, 0.0f, 1.0f, 0.0f };
	/// @brief `xyz` = collision plane normal, `w` = plane constant: `d = dot(p, xyz) - w`.
	FVec4 CollisionPlane{ 0.0f, 1.0f, 0.0f, 0.0f };
	/// @brief `xyz` = centre of the SDF volume's world box, `w` = its half extent (metres).
	///
	/// The sample SDF is an `R8_UNorm` 3D texture whose texel decodes as
	/// `distance = (texel * 2 - 1) * w`, so the same block addresses any box without a second texture.
	FVec4 SdfBounds{ 0.0f, 0.0f, 0.0f, 8.0f };
	/// @brief The view-projection used by depth-buffer collision and by the soft-particle fade.
	FMat4 ViewProj{};
	/// @brief Number of particle slots the pipeline owns (the dispatch's upper bound).
	std::uint32_t ParticleCapacity = 0;
	/// @brief Deterministic spawn seed; two frames with the same seed spawn the same particles.
	std::uint32_t Seed = 0;
	/// @brief `EVfxSortModeType` as its `uint32` value (`0` None / `1` ViewDepth / `2` ViewDistance).
	std::uint32_t SortMode = 0;
	/// @brief Low key bits reserved for the particle index (`0` when `SortMode == None`).
	std::uint32_t SortTieBreakBits = 0;
	/// @brief `EVfxGpuCollisionFlagType` bits (see `VFX/VfxGpuPipeline.h`).
	std::uint32_t CollisionFlags = 0;
	/// @brief Re-spawn budget, in permille of the dead slots per frame (`1000` = every dead slot).
	std::uint32_t SpawnBudget = 0;
	/// @brief `KVfxEmitterFlag*` bits.
	std::uint32_t Flags = 0;
	/// @brief Soft-particle fade distance in metres (`0` = hard edge).
	float SoftParticleDepthFadeDistance = 0.0f;
};

/// @brief One `VkDrawIndexedIndirectCommand`: 20 bytes, written ENTIRELY by the GPU.
///
/// Bit-for-bit the Vulkan struct (`IndexCount, InstanceCount, FirstIndex, VertexOffset,
/// FirstInstance`) and byte-compatible with `Maho::FRHIDrawIndexedIndirectCommand`. The whole point of
/// task W2B.3's pass 3 is that `InstanceCount` is `AliveCount` as the compute shader read it: no CPU
/// readback, no `vkCmdDrawIndexedIndirectCount` workaround, no host round trip inside a frame.
struct FGpuVfxDrawIndirectArgs
{
	std::uint32_t IndexCount    = 0; ///< 0  indices per instance (`KVfxGpuQuadIndexCount == 6`)
	std::uint32_t InstanceCount = 0; ///< 4  live particles, straight from the compaction counter
	std::uint32_t FirstIndex    = 0; ///< 8  index buffer offset
	std::int32_t  VertexOffset  = 0; ///< 12 base vertex
	std::uint32_t FirstInstance = 0; ///< 16 first instance id
};

/// @brief Indices of one camera-facing quad (`2` triangles, no index buffer rotation).
inline constexpr std::uint32_t KVfxGpuQuadIndexCount = 6u;

static_assert(sizeof(FGpuVfxParticle) == VfxDetail::KVfxParticleBufferStructBytes_Particles,
	"FGpuVfxParticle is the std430 record `Shaders/Blocks/VfxParticleBuffer.block` generates: 4 vec4 = "
	"64 B, and the size comes from that .block rather than from a literal here");
static_assert(VfxDetail::KVfxParticleBufferStride_Particles == sizeof(FGpuVfxParticle),
	"the std430 ARRAY STRIDE of `Particles[]` must equal the record's size, so element `i` starts exactly "
	"`i * sizeof(FGpuVfxParticle)` bytes into the buffer a caller indexes on the CPU");
static_assert(alignof(FGpuVfxParticle) == 16u, "FGpuVfxParticle must be 16-byte aligned (vec4 members)");
static_assert(offsetof(FGpuVfxParticle, Position)
			== VfxDetail::KVfxParticleBufferOffset_Particles_PositionAge
		&& offsetof(FGpuVfxParticle, Velocity)
			== VfxDetail::KVfxParticleBufferOffset_Particles_VelocitySize
		&& offsetof(FGpuVfxParticle, Color) == VfxDetail::KVfxParticleBufferOffset_Particles_Color
		&& offsetof(FGpuVfxParticle, Lifetime) == VfxDetail::KVfxParticleBufferOffset_Particles_Misc,
	"the four `vec4` GROUPS of FGpuVfxParticle start exactly where the generated `VfxParticle` record "
	"puts them (`PositionAge` / `VelocitySize` / `Color` / `Misc`)");
static_assert(offsetof(FGpuVfxParticle, Age) == 12u && offsetof(FGpuVfxParticle, Size) == 28u
		&& offsetof(FGpuVfxParticle, Rotation) == 52u && offsetof(FGpuVfxParticle, SeedUnit) == 56u
		&& offsetof(FGpuVfxParticle, Alive) == 60u,
	"FGpuVfxParticle must mirror the GLSL `struct VfxParticle` field for field: the scalars share a vec4 "
	"with the vector before them, a packing the .block describes as a GROUP, so these five offsets stay "
	"hand-written -- and follow their group automatically");

/// @brief The emitter block's byte size, GENERATED from `Shaders/Blocks/VfxEmitter.block`.
///
/// `VfxDetail::KVfxEmitterBlockBytes` is the end of the last field rounded up to the block's largest
/// std140 alignment, and it is produced by the SAME pass that wrote the `layout(offset = N)` of the GLSL
/// block (`cmake/MahoUboLayout.cmake` emits both halves from one arithmetic). There is no hand-computed
/// byte count left in this header: adding or growing a field moves this constant, the GLSL and the
/// offsets below together. The alias exists so a consumer can size a staging block without opening
/// `VfxDetail`.
inline constexpr std::uint32_t KVfxEmitterBlockBytes = VfxDetail::KVfxEmitterBlockBytes;

static_assert(sizeof(FGpuVfxEmitterUniform) == KVfxEmitterBlockBytes,
	"FGpuVfxEmitterUniform must be EXACTLY the generated std140 block: the .block file is the single "
	"source of truth for its field list, order and byte size");
static_assert(alignof(FGpuVfxEmitterUniform) == 16u, "the uniform block is 16-byte aligned");

// ── THE CPU <-> GLSL LAYOUT GUARD ────────────────────────────────────────────────────────────────
//
// These asserts are the whole point of the generator: `offsetof` is the CPU compiler's answer,
// `VfxDetail::KVfxEmitterOffset_<Field>` is the GPU's (from the same std140 pass that emitted the GLSL
// `layout(offset = N)`), and a field that moves in ONE of the two places fails HERE -- at compile time,
// in every translation unit that includes this header. Before this, the guard was `offsetof` against a
// hand-WRITTEN number: it caught a field that grew, but a number edited on both sides at once (the
// realistic mistake while adding a field) compared equal against a shader that no longer matched.
//
// There is no array member in this block, so every field is an `offsetof` assert and the `sizeof` above
// closes the block. There are exactly twenty of them: one per line of the `.block`.
static_assert(offsetof(FGpuVfxEmitterUniform, Timing) == VfxDetail::KVfxEmitterOffset_Timing,
	"Timing: the C++ offsetof must equal the generated std140 offset");
static_assert(offsetof(FGpuVfxEmitterUniform, LifetimeSpeed) == VfxDetail::KVfxEmitterOffset_LifetimeSpeed,
	"LifetimeSpeed: the C++ offsetof must equal the generated std140 offset");
static_assert(offsetof(FGpuVfxEmitterUniform, Shape) == VfxDetail::KVfxEmitterOffset_Shape,
	"Shape: the C++ offsetof must equal the generated std140 offset");
static_assert(offsetof(FGpuVfxEmitterUniform, ColorStart) == VfxDetail::KVfxEmitterOffset_ColorStart,
	"ColorStart: the C++ offsetof must equal the generated std140 offset");
static_assert(offsetof(FGpuVfxEmitterUniform, ColorEnd) == VfxDetail::KVfxEmitterOffset_ColorEnd,
	"ColorEnd: the C++ offsetof must equal the generated std140 offset");
static_assert(offsetof(FGpuVfxEmitterUniform, Origin) == VfxDetail::KVfxEmitterOffset_Origin,
	"Origin: the C++ offsetof must equal the generated std140 offset");
static_assert(offsetof(FGpuVfxEmitterUniform, Gravity) == VfxDetail::KVfxEmitterOffset_Gravity,
	"Gravity: the C++ offsetof must equal the generated std140 offset");
static_assert(offsetof(FGpuVfxEmitterUniform, CameraPosition) == VfxDetail::KVfxEmitterOffset_CameraPosition,
	"CameraPosition: the C++ offsetof must equal the generated std140 offset");
static_assert(offsetof(FGpuVfxEmitterUniform, CameraDirection) == VfxDetail::KVfxEmitterOffset_CameraDirection,
	"CameraDirection: the C++ offsetof must equal the generated std140 offset");
static_assert(offsetof(FGpuVfxEmitterUniform, CollisionPlane) == VfxDetail::KVfxEmitterOffset_CollisionPlane,
	"CollisionPlane: the C++ offsetof must equal the generated std140 offset");
static_assert(offsetof(FGpuVfxEmitterUniform, SdfBounds) == VfxDetail::KVfxEmitterOffset_SdfBounds,
	"SdfBounds: the C++ offsetof must equal the generated std140 offset");
static_assert(offsetof(FGpuVfxEmitterUniform, ViewProj) == VfxDetail::KVfxEmitterOffset_ViewProj,
	"ViewProj: the C++ offsetof must equal the generated std140 offset");
static_assert(offsetof(FGpuVfxEmitterUniform, ParticleCapacity)
		== VfxDetail::KVfxEmitterOffset_ParticleCapacity,
	"ParticleCapacity: the C++ offsetof must equal the generated std140 offset");
static_assert(offsetof(FGpuVfxEmitterUniform, Seed) == VfxDetail::KVfxEmitterOffset_Seed,
	"Seed: the C++ offsetof must equal the generated std140 offset");
static_assert(offsetof(FGpuVfxEmitterUniform, SortMode) == VfxDetail::KVfxEmitterOffset_SortMode,
	"SortMode: the C++ offsetof must equal the generated std140 offset");
static_assert(offsetof(FGpuVfxEmitterUniform, SortTieBreakBits)
		== VfxDetail::KVfxEmitterOffset_SortTieBreakBits,
	"SortTieBreakBits: the C++ offsetof must equal the generated std140 offset");
static_assert(offsetof(FGpuVfxEmitterUniform, CollisionFlags) == VfxDetail::KVfxEmitterOffset_CollisionFlags,
	"CollisionFlags: the C++ offsetof must equal the generated std140 offset");
static_assert(offsetof(FGpuVfxEmitterUniform, SpawnBudget) == VfxDetail::KVfxEmitterOffset_SpawnBudget,
	"SpawnBudget: the C++ offsetof must equal the generated std140 offset");
static_assert(offsetof(FGpuVfxEmitterUniform, Flags) == VfxDetail::KVfxEmitterOffset_Flags,
	"Flags: the C++ offsetof must equal the generated std140 offset");
static_assert(offsetof(FGpuVfxEmitterUniform, SoftParticleDepthFadeDistance)
		== VfxDetail::KVfxEmitterOffset_SoftParticleDepthFadeDistance,
	"SoftParticleDepthFadeDistance (GLSL `Emitter.SoftFadeDistance`): the C++ offsetof must equal the "
	"generated std140 offset -- the `.block`'s `as SoftFadeDistance` is the only name the two halves "
	"spell differently, and it is spelled in exactly one place");

static_assert(sizeof(FGpuVfxDrawIndirectArgs) == 20u,
	"FGpuVfxDrawIndirectArgs must be exactly VkDrawIndexedIndirectCommand's 20 bytes");
static_assert(offsetof(FGpuVfxDrawIndirectArgs, IndexCount) == 0u
		&& offsetof(FGpuVfxDrawIndirectArgs, InstanceCount) == 4u
		&& offsetof(FGpuVfxDrawIndirectArgs, FirstIndex) == 8u
		&& offsetof(FGpuVfxDrawIndirectArgs, VertexOffset) == 12u
		&& offsetof(FGpuVfxDrawIndirectArgs, FirstInstance) == 16u,
	"the five indirect fields are packed 4 bytes apart, exactly like the Vulkan struct");

static_assert(std::is_trivially_copyable_v<FGpuVfxParticle>
		&& std::is_trivially_copyable_v<FGpuVfxEmitterUniform>
		&& std::is_trivially_copyable_v<FGpuVfxDrawIndirectArgs>
		&& std::is_trivially_copyable_v<FVfxMeshInstance>,
	"every GPU-facing record crosses the DLL boundary by memcpy, so it must stay trivially copyable");
static_assert(std::is_standard_layout_v<FGpuVfxParticle>
		&& std::is_standard_layout_v<FGpuVfxEmitterUniform>
		&& std::is_standard_layout_v<FGpuVfxDrawIndirectArgs>
		&& std::is_standard_layout_v<FVfxMeshInstance>,
	"every GPU-facing record's offsetof layout must be well defined");

// =============================================================================================
// 4. The service
// =============================================================================================

/// @brief The VFX service (implemented by the anonymous `VFX.dll`).
class IVfxService
{
public:
	virtual ~IVfxService() = default;

	// -- Lifecycle -------------------------------------------------------------------------------
	virtual bool Startup()  = 0;
	virtual void Shutdown() = 0;
	[[nodiscard]] virtual bool IsStarted() const noexcept = 0;

	// -- System registry -------------------------------------------------------------------------
	/// @brief Registers (or replaces) a declarative system description under its `SystemId`.
	virtual bool RegisterSystem(const FVfxSystemDesc& Desc) = 0;
	virtual bool UnregisterSystem(std::uint32_t SystemId) = 0;
	[[nodiscard]] virtual bool HasSystem(std::uint32_t SystemId) const = 0;
	[[nodiscard]] virtual std::uint32_t GetSystemCount() const = 0;

	// -- Instances -------------------------------------------------------------------------------
	/// @brief Spawns one instance of a registered system at `WorldPos` with a deterministic `Seed`.
	///
	/// The seed selects every random draw of the instance, so spawning the same system twice with the
	/// same seed (and ticking both identically) yields bit-identical particle positions.
	virtual bool SpawnSystem(std::uint32_t SystemId, const FVec3& WorldPos, std::uint32_t Seed,
		FVfxInstanceHandle& OutHandle) = 0;
	virtual bool DespawnInstance(FVfxInstanceHandle Instance) = 0;
	/// @brief Moves a live instance (a projectile trail follows its owner).
	virtual bool SetInstancePosition(FVfxInstanceHandle Instance, const FVec3& WorldPos) = 0;
	[[nodiscard]] virtual bool IsInstanceAlive(FVfxInstanceHandle Instance) const = 0;

	// -- Simulation ------------------------------------------------------------------------------
	/// @brief Advances every live instance by `Dt`.
	///
	/// `SdfFn` is optional; a null pointer means emitters that ask for collision simply do not collide
	/// (their particles keep falling). Fixed sub-stepping is NOT applied: a caller that wants a stable
	/// trajectory drives this with its own fixed step, which is what makes the result reproducible.
	virtual void Tick(float Dt, FVfxSdfSampleFn SdfFn, void* UserData) = 0;

	// -- Rendering -------------------------------------------------------------------------------
	/// @brief Exports the current particles as sprites and ribbon vertices.
	virtual void BuildRenderBatch(FVfxRenderBatch& OutBatch) = 0;

	// -- Diagnostics -----------------------------------------------------------------------------
	[[nodiscard]] virtual std::uint32_t GetLiveParticleCount() const = 0;
	[[nodiscard]] virtual std::uint32_t GetLiveInstanceCount() const = 0;
	[[nodiscard]] virtual FVfxStats GetStats() const = 0;
	/// @brief Drops every system and instance. The instance stays usable.
	virtual void Clear() = 0;

	// -- Sorting view (Wave 2B / W2B.3, APPENDED at the very end on purpose) -----------------------
	/// @brief Sets the camera the next `BuildRenderBatch` sorts against.
	///
	/// Only emitters whose `FVfxEmitterDesc::SortMode` is `ViewDepth` / `ViewDistance` are affected:
	/// their exported instances are ordered FAR-FIRST (the alpha-blending order a premultiplied /
	/// straight-alpha particle pass needs), with the particle index as the tie-break, so the result is
	/// deterministic for a given camera and frame. `None` emitters keep their pool order untouched.
	///
	/// The default view (never set, or `Direction` of zero length) is "no sorting", which is exactly the
	/// pre-Wave-2B behaviour -- that is why this could be appended without changing a single existing
	/// call site. The GPU twin of this contract is `EVfxSortModeType` inside
	/// `FGpuVfxEmitterUniform` (`VFX/VfxGpuPipeline.h`), which sorts 65,536+ particles on the device
	/// with the identical key arithmetic.
	///
	/// @param CameraPosition World-space camera origin.
	/// @param CameraDirection World-space camera forward axis (normalised here; a zero vector disables
	///        sorting).
	virtual void SetSortView(const FVec3& CameraPosition, const FVec3& CameraDirection) = 0;
};

/// @brief Anonymous cross-DLL lookup; `nullptr` when the plugin is not installed.
[[nodiscard]] inline IVfxService* GetVfxService() noexcept
{
	return GetService<IVfxService>();
}

} // namespace Maho

static_assert(sizeof(Maho::FVfxInstanceHandle) == 8
		&& std::is_trivially_copyable_v<Maho::FVfxInstanceHandle>,
	"An instance handle must stay an 8-byte {Index, Generation} value");
static_assert(std::is_trivially_copyable_v<Maho::FVfxEmitterDesc>
		&& std::is_trivially_copyable_v<Maho::FVfxSystemDesc>
		&& std::is_trivially_copyable_v<Maho::FVfxSpriteInstance>
		&& std::is_trivially_copyable_v<Maho::FVfxRibbonVertex>
		&& std::is_trivially_copyable_v<Maho::FVfxRenderBatch>
		&& std::is_trivially_copyable_v<Maho::FVfxStats>,
	"Every VFX value that crosses the DLL boundary must stay trivially copyable");
static_assert(sizeof(Maho::FVfxMeshInstance) == 64u,
	"A mesh-particle instance is 64 B: the same size as an FGpuVfxParticle, so a GPU renderer can copy "
	"the compacted record into the instance stream without a repack");
static_assert(sizeof(Maho::FVfxMeshInstance) == sizeof(Maho::FGpuVfxParticle),
	"the mesh instance and the GPU particle must stay the same size (the one-memcpy bridge)");

// The two Wave-2B enum extensions are APPENDS, so every pre-existing enumerator keeps its value: an
// asset or a serialised game-data blob that stored "1" still means Ribbon after this header changed.
static_assert(static_cast<std::uint8_t>(Maho::EVfxRenderType::SpriteBillboard) == 0u
		&& static_cast<std::uint8_t>(Maho::EVfxRenderType::Ribbon) == 1u
		&& static_cast<std::uint8_t>(Maho::EVfxRenderType::MeshParticle) == 2u
		&& static_cast<std::uint8_t>(Maho::EVfxRenderType::Count) == 3u,
	"EVfxRenderType appended MeshParticle at 2 (SpriteBillboard / Ribbon keep 0 / 1)");
static_assert(std::is_same_v<Maho::EVfxRendererType, Maho::EVfxRenderType>,
	"EVfxRendererType is an ALIAS of EVfxRenderType, never a second enum");
static_assert(static_cast<std::uint8_t>(Maho::EVfxSortModeType::None) == 0u
		&& static_cast<std::uint8_t>(Maho::EVfxSortModeType::ViewDepth) == 1u
		&& static_cast<std::uint8_t>(Maho::EVfxSortModeType::ViewDistance) == 2u,
	"EVfxSortModeType keeps None == 0 so an unset emitter keeps the historical pool order");
