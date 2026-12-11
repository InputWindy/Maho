/// @file
/// @brief `FVfxGpuPipeline` -- the REAL Niagara-style GPU compute particle pipeline (task W2B.3, audit
///        items M52-M54): spawn + simulate + depth/plane/SDF collision + atomic alive compaction, sort
///        key generation + GPU bitonic sort, and GPU-side draw-indirect-args generation, all in GLSL 450.
///
/// What it is, and what it is not:
///   - it IS the executable mechanism: one 272-byte uniform block, six Set 0 SSBOs, two sampled
///     textures, four compute pipelines and a fixed dispatch sequence that a caller records into its
///     OWN command list (an RDG pass, a bake, a headless test);
///   - it is NOT a renderer feature. It owns no pass, no target and no view; `RecordDrawIndirect`
///     records the indirect draw command itself, and the vertex/fragment stages behind it belong to
///     whoever bound the pipeline. `KVfxSoftParticleFragmentGlsl` is the fragment snippet that side
///     needs, shipped here so it can never drift from the depth convention the compute pass uses.
///
/// Why the implementation is header-only (`inline`) rather than a `VFX.dll` export -- and this is the
/// reason the whole design is shaped this way:
///   - `VFX.dll` must keep its PE import table at `MahoCore.dll + CRT + KERNEL32.dll`. The GPU pipeline
///     needs `RHI` to dispatch and a shader compiler to build SPIR-V, and EITHER of those as a `.lib`
///     import would break that guarantee;
///   - the only thing a consumer cannot do itself is turn GLSL into SPIR-V, and that is the anonymous
///     header-only `IShaderProgramLibrary` (`AcquireGlslStage`, zero `.lib`); everything else
///     is `IRHI` virtual calls. Keeping the driver inline therefore adds NOT ONE symbol to `VFX.dll`'s
///     export table, not one byte to `IVfxService`'s vtable, and not one entry to its import table --
///     exactly the pattern `Render/GpuSkinning.h` established for task W1B.2.
///
/// The four passes (each one dispatch, except pass 2 which is a pass per bitonic stage):
///
///   Pass 1  Spawn + Simulate + collide + ATOMIC ALIVE COMPACTION
///           one thread per slot; gravity, curl-noise turbulence, damped integration, optional
///           plane / SDF / depth collision with restitution, then `atomicAdd(AliveCount)` +
///           `AliveIndices[slot] = particle`. 65,536 particles per frame is one 1024-workgroup
///           dispatch, and the capacity ceiling is 1,048,576 (a `uint32` index space).
///   Pass 2  SORT KEY GEN + GPU BITONIC SORT
///           a 32-bit key `(quantised view depth << TieBreakBits) | particleIndex` -- Niagara's
///           `SortKey |= EmitterKey` trick from `NiagaraSortKeyGen.usf` generalised to the whole word,
///           which is what makes the sorted key sequence strictly increasing -- then the classic
///           `log2(N) * (log2(N) + 1) / 2` compare-exchange dispatches, 136 of them for 65,536 keys.
///   Pass 3  DRAW INDIRECT ARGS GEN
///           one thread reads `AliveCount` and writes all five `VkDrawIndexedIndirectCommand` fields,
///           exactly like `NiagaraDrawIndirectArgsGen.usf`: `indexCount = 6`, `instanceCount =
///           AliveCount`. Zero CPU readback, zero `drawIndirectCount` workaround.
///
/// Set 0 slot layout (Wave 0's widened table; the storage-buffer group is `12 .. 19`, storage images
/// stay strictly at `20 .. 23` and this pass needs none of them).
///
/// EVERY row below is declared ONCE, in `Public/VFX/Shaders/Blocks/*.block`, and generated at build time
/// into `<build>/.../GeneratedUboLayout/*.generated.h`: the GLSL declaration the kernels splice, the C++
/// offsets `IVFX.h` / this header pin with `offsetof`, and the `binding` this table names. No number in
/// this docstring is written anywhere else -- the descriptor set layout reads `K<Prefix>Binding`, and
/// `Commands.BindStorageBuffer` reads the slot derived from it.
/// @code
///   binding  0 (uniform 0) : emitter block        FGpuVfxEmitterUniform (272 B x 16 ring)  CpuToGpu
///   binding  4 (tex     0) : SDF volume            R8_UNorm 3D, `distance=(t*2-1)*half` Sampled
///   binding  5 (tex     1) : linear scene depth    R32_SFloat 2D (soft particles)       Sampled
///   binding 12 (ssbo    0) : particles             FGpuVfxParticle[MaxParticles]        GpuOnly
///   binding 13 (ssbo    1) : alive indices         uint[MaxParticles]                   GpuOnly
///   binding 14 (ssbo    2) : alive count           uint[16] (atomic + telemetry)        GpuOnly
///   binding 15 (ssbo    3) : sort keys             uint[SortCapacity]                   GpuOnly
///   binding 16 (ssbo    4) : sorted indices        uint[SortCapacity]                   GpuOnly
///   binding 17 (ssbo    5) : draw indirect args    FGpuVfxDrawIndirectArgs (20 B)       GpuOnly
///   push constants         : sort pass descriptor  FGpuVfxSortPass (16 B, offset 0)
/// @endcode
/// The six storage rows come from `VfxParticleBuffer.block` / `VfxAliveIndexBuffer.block` /
/// `VfxAliveCountBuffer.block` / `VfxSortKeyBuffer.block` / `VfxSortedIndexBuffer.block` /
/// `VfxDrawArgsBuffer.block`; the push constant row from `VfxSortPassBlock.block`. The emitter row is
/// `VfxEmitter.block`, whose binding is spelled `GD_UBO_BINDING` (a macro the assembler emits from
/// `KVfxGpuEmitterUniformBinding`), so even that slot exists in exactly one place.
///
/// Arithmetic contract: the CPU twin in this header (`VfxSpawnParticleCpu` / `VfxSimulateParticleCpu`)
/// performs exactly the accumulation order of the GLSL kernels -- age first, then dead-slot early-out,
/// then `v += g*dt`, then `v += curl*strength*dt`, then `v /= (1 + drag*dt)`, then `p += v*dt`, then
/// collision, then the age-fraction size/colour lerp -- so a test can grade the 65,536-particle device
/// run against a pure-CPU oracle instead of eyeballing a picture.
#pragma once

#include <VFX/IVFX.h>

// `MAHO_CHECKF`: a kernel that lost its `//@MAHO_UBO_BLOCK@` line is a CONTRACT violation, and it has
// to fail at the ASSEMBLY point (with a message that names the marker) instead of as a shader-compile
// error on the first frame that needs the kernel. Core's `ReportFatal` is already in `VFX.dll`'s import
// table (`MahoCore.dll`), so this header adds no link dependency.
#include <Core/Base/Fatal.h>

#include <Math/IMath.h>
#include <Render/IRender.h>
#include <Render/ShaderProgramDesc.h>
#include <RHI/IRHI.h>
#include <Shader/IShaderProgramLibrary.h>

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace Maho
{

// =============================================================================================
// 1. The Set 0 contract (frozen, and derived from `IRHI`'s own constants)
// =============================================================================================

/// @brief Storage-buffer SLOT (0-based, `binding = KStorageBufferBindingBase + Slot`) of each SSBO.
///
/// DERIVED from the `binding` clause of the block's own `.block` file, not written here: the generated
/// `K<Prefix>Binding` is the very number the shader's `layout(std430, ..., binding = N) buffer` spells
/// and the very number `Commands.BindStorageBuffer(<slot>)` resolves, so `Shaders/Blocks/*.block` is
/// the single place `12 .. 17` exists in this plugin. Moving a buffer in a `.block` moves the bind
/// call with it (and trips the frozen-band asserts below if it leaves the storage group).
inline constexpr std::uint32_t KVfxGpuParticleSlot =
	VfxDetail::KVfxParticleBufferBinding - KStorageBufferBindingBase;
inline constexpr std::uint32_t KVfxGpuAliveIndexSlot =
	VfxDetail::KVfxAliveIndexBufferBinding - KStorageBufferBindingBase;
inline constexpr std::uint32_t KVfxGpuAliveCountSlot =
	VfxDetail::KVfxAliveCountBufferBinding - KStorageBufferBindingBase;
inline constexpr std::uint32_t KVfxGpuSortKeySlot =
	VfxDetail::KVfxSortKeyBufferBinding - KStorageBufferBindingBase;
inline constexpr std::uint32_t KVfxGpuSortedIndexSlot =
	VfxDetail::KVfxSortedIndexBufferBinding - KStorageBufferBindingBase;
inline constexpr std::uint32_t KVfxGpuDrawArgsSlot =
	VfxDetail::KVfxDrawArgsBufferBinding - KStorageBufferBindingBase;

/// @brief How many Set 0 storage-buffer slots the pipeline declares (`6`, at bindings `12 .. 17`).
///
/// The band is `[KVfxParticleBufferBinding, KVfxDrawArgsBufferBinding]`, so the count is the SPAN of
/// those two generated numbers: a seventh buffer appended to the `.block` set widens the count and the
/// descriptor-set layout in the same edit, and the frozen-band asserts below reject a hole in it.
inline constexpr std::uint32_t KVfxGpuStorageBufferBindingCount =
	VfxDetail::KVfxDrawArgsBufferBinding - VfxDetail::KVfxParticleBufferBinding + 1u;

/// @brief Sampled-texture slots: `0` = SDF volume (binding 4), `1` = linear scene depth (binding 5).
inline constexpr std::uint32_t KVfxGpuSdfTextureSlot      = 0u;
inline constexpr std::uint32_t KVfxGpuSceneDepthSlot      = 1u;
inline constexpr std::uint32_t KVfxGpuSampledTextureBindingCount = 2u;

/// @brief Uniform-buffer slots (`1`: the emitter block at binding 0).
inline constexpr std::uint32_t KVfxGpuUniformBindingCount = 1u;

/// @brief The `set 0` uniform slot the emitter block (`VfxEmitterBlock as Emitter`) occupies.
///
/// FROZEN at `0`: it is the slot the four kernels were authored against and the one
/// `IRHICommandList::BindUniformBuffer` binds in `BindPassResources`, while the generated GLSL names it
/// through the `GD_UBO_BINDING` macro that `BuildVfxKernelSource` emits from THIS value. The shader text
/// therefore carries no binding number, and the declaration, the descriptor-set shape
/// (`KVfxGpuUniformBindingCount`) and the bind call cannot drift.
inline constexpr std::uint32_t KVfxGpuEmitterUniformBinding = 0u;

static_assert(KVfxGpuEmitterUniformBinding < KVfxGpuUniformBindingCount,
	"the emitter block must occupy one of the uniform slots the pipeline layout declares");

/// @brief The workgroup width every kernel is compiled with (`local_size_x`).
inline constexpr std::uint32_t KVfxGpuThreadGroupSize = 64u;

/// @brief Push-constant bytes the sort kernels read (`FGpuVfxSortPass`, 16 B).
///
/// An ALIAS of the generated `KVfxSortPassBlockBytes`, because for a `pushconstant` block that number
/// IS the `VkPushConstantRange::size`: the pipeline layout, `Commands.PushComputeConstants` and the
/// `layout(push_constant, std430)` declaration in the two sort kernels therefore come from ONE
/// std430 pass. Nothing here recomputes it from `sizeof` -- the `sizeof` is asserted AGAINST it.
inline constexpr std::uint32_t KVfxGpuSortPushConstantBytes = VfxDetail::KVfxSortPassBlockBytes;

/// @brief How many UNIFORM RING SLOTS the pipeline owns.
///
/// A persistently mapped uniform buffer may NOT be rewritten for work that is still queued: if a caller
/// records frames N and N+1 into the SAME submission, both dispatch chains would read whatever the block
/// happens to hold at SUBMIT time -- which would silently make every frame of a batch use the last
/// frame's parameters. The ring closes that hole: `UploadUniform(Uniform, Slot)` writes one slot and
/// `RecordFrame(Commands, Uniform, Slot)` binds exactly that 272-byte range, so a 2-frames-in-flight
/// renderer (and an acceptance test that records several frames into one submission) is correct with no
/// host round trip and no second buffer.
inline constexpr std::uint32_t KVfxGpuUniformRingSlots = 16u;

/// @brief Byte stride between two uniform ring slots.
///
/// `>= sizeof(FGpuVfxEmitterUniform)` (272) and a multiple of 256, the worst-case
/// `minUniformBufferOffsetAlignment` Vulkan allows -- so every slot binding is legal on every device.
inline constexpr std::uint32_t KVfxGpuUniformSlotStride = 512u;

/// @brief Largest capacity the pipeline accepts (a `uint32` index space, and 64 MiB of particles).
inline constexpr std::uint32_t KVfxGpuMaxParticles = 1048576u;

/// @brief Largest number of low key bits reserved for the particle index (leaves 12 depth bits).
inline constexpr std::uint32_t KVfxGpuMaxSortTieBreakBits = 20u;

/// @brief Clock rate of the curl-noise phase drift, in radians per second (the GLSL literal's twin).
inline constexpr float KVfxGpuNoiseTimeScale = 0.7f;

/// @brief Spatial frequency of the curl field, in `1/metre` (mirrors `KVfxCurlFrequency` in `IVFX.h`).
inline constexpr float KVfxGpuCurlFrequency = 1.5f;

/// @brief How many `uint`s the alive-count buffer holds (0 = counter, 1 = published count, 2..15 pad).
inline constexpr std::uint32_t KVfxGpuAliveCountWordCount = 16u;

// The Set 0 storage band is a property of the SIX `.block` files now, so what is pinned here is that
// the generator put them where the frozen table says: `12 .. 17`, gapless and in the historical order.
// A `.block` whose `binding` moved fails the build of every consumer instead of failing at the
// validation layer on the first frame that dispatches.
static_assert(VfxDetail::KVfxParticleBufferBinding == 12u
		&& VfxDetail::KVfxAliveIndexBufferBinding == 13u
		&& VfxDetail::KVfxAliveCountBufferBinding == 14u
		&& VfxDetail::KVfxSortKeyBufferBinding == 15u
		&& VfxDetail::KVfxSortedIndexBufferBinding == 16u
		&& VfxDetail::KVfxDrawArgsBufferBinding == 17u,
	"the six particle SSBOs keep their frozen Set 0 bindings 12..17 (the storage group's first six "
	"slots): `KVfxGpu*Slot` is derived from these generated numbers, so this is the ONE place the "
	"band is written -- in the .block files");
static_assert(VfxDetail::KVfxParticleBufferSet == 0u && VfxDetail::KVfxAliveIndexBufferSet == 0u
		&& VfxDetail::KVfxAliveCountBufferSet == 0u && VfxDetail::KVfxSortKeyBufferSet == 0u
		&& VfxDetail::KVfxSortedIndexBufferSet == 0u && VfxDetail::KVfxDrawArgsBufferSet == 0u,
	"every particle SSBO is declared in descriptor set 0 (the ONE set the pipeline layout declares)");
static_assert(KVfxGpuParticleSlot == 0u && KVfxGpuDrawArgsSlot == 5u,
	"the six SSBOs occupy the CONTIGUOUS slots 0..5 so one count describes the whole layout");
static_assert(KStorageBufferBindingBase + KVfxGpuStorageBufferBindingCount
		<= KStorageBufferBindingBase + KMaxStorageBufferBindings,
	"the particle SSBOs must fit inside the Set 0 storage-buffer group (12..19)");
static_assert(KStorageBufferBindingBase + KVfxGpuStorageBufferBindingCount <= KStorageImageBindingBase,
	"the particle SSBOs must END before the storage-image group starts (20..23)");
static_assert(KMaxUniformBindings + KVfxGpuSampledTextureBindingCount <= KStorageBufferBindingBase,
	"the two sampled textures must fit inside the sampled-texture group (4..11)");
static_assert(KStorageBufferBindingBase == 12u && KStorageImageBindingBase == 20u
		&& KMaxStorageBufferBindings == 8u,
	"the Set 0 table is storage 12..19 / images 20..23 (no slot is stolen)");
static_assert(KVfxGpuSortPushConstantBytes == 16u && KVfxGpuSortPushConstantBytes <= 128u,
	"Vulkan guarantees 128 push-constant bytes; the 16-byte sort descriptor uses an eighth of them");
static_assert(sizeof(FGpuVfxParticle) == 64u && sizeof(FGpuVfxEmitterUniform) == KVfxEmitterBlockBytes
		&& sizeof(FGpuVfxDrawIndirectArgs) == 20u,
	"the three GPU records that cross the DLL boundary keep their frozen strides (the emitter block's "
	"size is GENERATED from Shaders/Blocks/VfxEmitter.block, not written here)");
static_assert(KVfxGpuUniformSlotStride >= sizeof(FGpuVfxEmitterUniform)
		&& (KVfxGpuUniformSlotStride % 256u) == 0u,
	"a uniform ring slot must hold the whole block and honour the 256-byte worst-case alignment");
static_assert(KVfxGpuUniformRingSlots > 0u && KVfxGpuUniformRingSlots <= 64u,
	"the uniform ring is small enough to stay a compile-time index and big enough for any frame ring");
static_assert(sizeof(FGpuVfxDrawIndirectArgs) == sizeof(FRHIDrawIndexedIndirectCommand)
		&& offsetof(FGpuVfxDrawIndirectArgs, IndexCount)
			== offsetof(FRHIDrawIndexedIndirectCommand, IndexCount)
		&& offsetof(FGpuVfxDrawIndirectArgs, InstanceCount)
			== offsetof(FRHIDrawIndexedIndirectCommand, InstanceCount)
		&& offsetof(FGpuVfxDrawIndirectArgs, FirstInstance)
			== offsetof(FRHIDrawIndexedIndirectCommand, FirstInstance),
	"the plugin's indirect record IS the RHI's VkDrawIndexedIndirectCommand (no conversion anywhere)");

// =============================================================================================
// 2. Collision modes
// =============================================================================================

/// @brief Which collision resolvers pass 1 runs after integrating a particle (a bitmask; combinable).
///
/// A closed `Type`-suffixed enum rather than three booleans: the resolvers are orthogonal and their
/// order matters (the plane first, so an SDF character standing on the floor still settles), so the
/// value that crosses into `FGpuVfxEmitterUniform::CollisionFlags` is one mask, not three flags whose
/// legality has to be re-derived by every consumer.
enum class EVfxGpuCollisionFlagType : std::uint32_t
{
	None  = 0u,        ///< free flight
	Plane = 1u << 0u,  ///< analytic half-space, `dot(p, n) - w`
	Sdf   = 1u << 1u,  ///< trilinear SDF volume, pushed out along the sampled gradient
	Depth = 1u << 2u,  ///< linear scene depth: the particle can never sink behind the geometry
};

[[nodiscard]] constexpr EVfxGpuCollisionFlagType operator|(EVfxGpuCollisionFlagType Lhs,
	EVfxGpuCollisionFlagType Rhs) noexcept
{
	return static_cast<EVfxGpuCollisionFlagType>(
		static_cast<std::uint32_t>(Lhs) | static_cast<std::uint32_t>(Rhs));
}

[[nodiscard]] constexpr bool HasFlag(EVfxGpuCollisionFlagType Value,
	EVfxGpuCollisionFlagType Flag) noexcept
{
	const std::uint32_t Bits = static_cast<std::uint32_t>(Flag);
	return Bits != 0u && (static_cast<std::uint32_t>(Value) & Bits) == Bits;
}

/// @brief The `uint32` a `FGpuVfxEmitterUniform::CollisionFlags` field carries.
[[nodiscard]] constexpr std::uint32_t VfxGpuCollisionFlags(EVfxGpuCollisionFlagType Flags) noexcept
{
	return static_cast<std::uint32_t>(Flags);
}

// =============================================================================================
// 3. Deterministic arithmetic shared by the kernels and the CPU twin
// =============================================================================================

/// @brief Smallest power of two `>= Capacity` (`1` for `Capacity <= 1`).
///
/// A bitonic sort is only defined on a power-of-two array, so the sort buffers are sized to this and
/// every slot in `[AliveCount, SortCapacity)` is padded with `0xFFFFFFFF` (which sorts last).
[[nodiscard]] constexpr std::uint32_t VfxGpuSortCapacity(std::uint32_t Capacity) noexcept
{
	std::uint32_t Result = 1u;
	while (Result < Capacity && Result < KVfxGpuMaxParticles)
	{
		Result <<= 1u;
	}
	return Result;
}

/// @brief Number of low key bits reserved for the particle index (`log2(SortCapacity)`).
[[nodiscard]] constexpr std::uint32_t VfxGpuSortTieBreakBits(std::uint32_t SortCapacity) noexcept
{
	std::uint32_t Bits = 0u;
	while (Bits < KVfxGpuMaxSortTieBreakBits && (1u << Bits) < SortCapacity)
	{
		++Bits;
	}
	return Bits;
}

/// @brief `log2(SortCapacity)` for a power of two (`0` for `1`).
[[nodiscard]] constexpr std::uint32_t VfxGpuSortStageCount(std::uint32_t SortCapacity) noexcept
{
	std::uint32_t Stages = 0u;
	while (Stages < 32u && (1u << Stages) < SortCapacity)
	{
		++Stages;
	}
	return Stages;
}

/// @brief How many compare-exchange dispatches a full bitonic sort of `SortCapacity` keys costs.
///
/// `log2(N) * (log2(N) + 1) / 2`: 136 for 65,536 keys, 210 for 1,048,576.
[[nodiscard]] constexpr std::uint32_t VfxGpuSortPassCount(std::uint32_t SortCapacity) noexcept
{
	const std::uint32_t Stages = VfxGpuSortStageCount(SortCapacity);
	return (Stages * (Stages + 1u)) / 2u;
}

/// @brief Workgroup count for `ThreadCount` threads at `LocalSize` per group (`ceil`).
[[nodiscard]] constexpr std::uint32_t VfxGpuDispatchGroupCount(std::uint32_t ThreadCount,
	std::uint32_t LocalSize = KVfxGpuThreadGroupSize) noexcept
{
	if (LocalSize == 0u)
	{
		return 0u;
	}
	return (ThreadCount + LocalSize - 1u) / LocalSize;
}

/// @brief Monotone `float -> uint32` order-preserving transform (handles negatives and `-0.0f`).
///
/// Distances are non-negative, but `ViewDepth` can be negative for a particle behind the camera, and a
/// raw `asuint` would then sort it as a huge positive number. This is the standard total-order mapping
/// (`sign ? ~bits : bits | 0x80000000`), and it is mirrored bit for bit in `KVfxSortKeyGenGlsl`.
[[nodiscard]] inline std::uint32_t VfxGpuOrderFloat(float Value) noexcept
{
	const std::uint32_t Bits = std::bit_cast<std::uint32_t>(Value);
	return ((Bits & 0x80000000u) != 0u) ? ~Bits : (Bits | 0x80000000u);
}

/// @brief The 32-bit sort key: quantised (far-first) depth in the high bits, index in the low bits.
///
/// @param SortValue       `dot(P - CamPos, CamDir)` for `ViewDepth`, `length(P - CamPos)` for
///                        `ViewDistance`.
/// @param ParticleIndex   The particle's slot; its low `TieBreakBits` bits are the tie-break, which is
///                        what makes two particles in the same depth bucket still ORDERED (and the sorted
///                        key sequence therefore strictly increasing).
/// @param TieBreakBits    `VfxGpuSortTieBreakBits(SortCapacity)`.
/// @param bSortByDepth    `false` for `EVfxSortModeType::None`: the depth bucket is fixed at `0`, so the
///                        key is the particle index alone.
[[nodiscard]] inline std::uint32_t VfxGpuBuildSortKey(float SortValue, std::uint32_t ParticleIndex,
	std::uint32_t TieBreakBits, bool bSortByDepth = true) noexcept
{
	const std::uint32_t Bits = std::clamp(TieBreakBits, 1u, KVfxGpuMaxSortTieBreakBits);
	std::uint32_t       Depth = 0u;
	if (bSortByDepth)
	{
		// FAR first: the far particle is blended first, so the key is the bitwise NOT of the ordered
		// distance (Niagara's `SortKey = ~SortKey; // Render far away first`).
		const std::uint32_t Ordered = ~VfxGpuOrderFloat(SortValue);
		// Clamp one bucket below the all-ones padding key, so a dead slot can never outrank a live one.
		const std::uint32_t DepthSlots = (0xFFFFFFFFu >> Bits);
		Depth = std::min(Ordered >> Bits, DepthSlots - 1u);
	}
	return (Depth << Bits) | (ParticleIndex & ((1u << Bits) - 1u));
}

/// @brief The key of a PADDING slot: every bit set, so it sorts after every live key.
inline constexpr std::uint32_t KVfxGpuPaddingSortKey = 0xFFFFFFFFu;

/// @brief The divergence-free curl field `curl(sin(K*y+phi), sin(K*z+phi), sin(K*x+phi))`; CPU twin.
[[nodiscard]] inline FVec3 VfxGpuCurlNoiseCpu(const FVec3& Position, float Phase) noexcept
{
	const float K = KVfxGpuCurlFrequency;
	return FVec3{
		-K * std::cos(K * Position.Z + Phase),
		-K * std::cos(K * Position.X + Phase),
		-K * std::cos(K * Position.Y + Phase) };
}

/// @brief The RNG state a slot's spawn draws from; the GLSL kernel computes the identical value.
[[nodiscard]] constexpr std::uint32_t VfxGpuSpawnState(std::uint32_t Index, std::uint32_t Seed) noexcept
{
	return Seed + ((Index + 1u) * 0x9E3779B9u);
}

// =============================================================================================
// 4. The GLSL 450 kernels
// =============================================================================================

/// @brief Pass 1: spawn + simulate + collide + atomic alive compaction (one thread per particle slot).
///
/// The `Flags & 1u` branch is the RESET pass: every slot re-seeds itself from the seed and the loop
/// returns without integrating or compacting. That is what makes the whole pipeline's initial state
/// reproducible on the device with no CPU upload of a particle array -- `RecordReset` records exactly
/// this dispatch, and the following frame integrates from it.
#include "Shaders/KVfxSimulateGlsl.glsl.h"

/// @brief Pass 2a: 32-bit sort key + payload generation (mirrors `NiagaraSortKeyGen.usf`).
#include "Shaders/KVfxSortKeyGenGlsl.glsl.h"

/// @brief Pass 2b: one bitonic compare-exchange stage (`k` block size, `j` distance).
///
/// The pair `(i, i^j)` is handled by the thread with the smaller index, and the direction comes from
/// `(i & k) == 0` -- the classic formulation that leaves the array fully ASCENDING after the final
/// `k == SortCapacity` stage. Each of the `VfxGpuSortPassCount` stages is one dispatch.
#include "Shaders/KVfxBitonicSortGlsl.glsl.h"

/// @brief Pass 3: draw-indirect-args generation (`NiagaraDrawIndirectArgsGen.usf`, one thread).
///
/// The five stores are the whole `VkDrawIndexedIndirectCommand`: `indexCount = 6` (two triangles per
/// camera-facing quad), `instanceCount = AliveCount`, and three zeros. Nothing on the host ever learns
/// the count, which is the difference between "an indirect draw" and a draw with a readback.
#include "Shaders/KVfxDrawIndirectArgsGlsl.glsl.h"

/// @brief Marker `KVfxSimulateGlsl` MUST contain (the workgroup width the CPU group count assumes).
inline constexpr std::string_view KVfxSimulateGlslThreadGroupMarker = "local_size_x = 64";
/// @brief Marker `KVfxSimulateGlsl` MUST contain (the compaction really writes the slot list).
inline constexpr std::string_view KVfxSimulateGlslCompactionMarker = "atomicAdd(AliveCounts[0]";
/// @brief Marker `KVfxSimulateGlsl` MUST contain (all three collision resolvers are in the kernel).
inline constexpr std::string_view KVfxSimulateGlslCollisionMarker = "VfxResolveCollisions";
/// @brief Marker `KVfxSortKeyGenGlsl` MUST contain (the key packer).
inline constexpr std::string_view KVfxSortKeyGenGlslMarker = "SortKeys[Index]";
/// @brief Marker `KVfxBitonicSortGlsl` MUST contain (the compare-exchange).
inline constexpr std::string_view KVfxBitonicSortGlslMarker = "SortKeys[Partner]";
/// @brief Marker `KVfxDrawIndirectArgsGlsl` MUST contain (the instance count store).
inline constexpr std::string_view KVfxDrawArgsGlslMarker = "DrawArgs[1] = Alive;";

// ── The `//@MAHO_UBO_BLOCK@` splice: one marker per generated parameter block ─────────────────────
//
// `Public/VFX/Shaders/Blocks/*.block` are the ONLY declaration of every parameter block this plugin
// binds -- the emitter uniform block (`VfxEmitter.block`), the six Set 0 storage buffers
// (`VfxParticleBuffer.block` .. `VfxDrawArgsBuffer.block`) and the sort push constant
// (`VfxSortPassBlock.block`). `maho_generate_ubo_layout` (cmake/MahoUboLayout.cmake) emits each of them
// at BUILD time, from ONE std140 / std430 pass, as three things at once: the C++ offsets `IVFX.h` and
// this header pin against `offsetof`, the `K<Prefix>Binding` / `K<Prefix>Set` numbers the descriptor
// layout above reads, and the `K<Prefix>BlockGlsl` text spliced below.
//
// Each `.glsl` keeps one `//@MAHO_UBO_BLOCK@` line at exactly the position its hand-written
// `layout(...) <Block> { ... } <inst>;` used to occupy. Since F2 (batch B5) that marker is consumed ONCE,
// at desc-CONSTRUCTION time, by `MakeMarkedProgramParts` / `AppendMarkedProgramParts`
// (`Render/ShaderProgramDesc.h`): the i-th marker of a kernel becomes the i-th `BlockDeclaration` PART of
// that kernel's `FShaderProgramDesc`, and the renderer's assembler -- not a text search -- decides where
// the declaration lands. The pre-F2 splice survives as the `DIAGNOSTIC-ONLY`
// `BuildVfxKernelSourceLegacy`, which is the byte-level oracle of the migration.
//
// WHY A PER-KERNEL LIST rather than "one text for the one marker": the four kernels do NOT declare the
// same blocks -- the bitonic stage reads no emitter block and the args stage touches two SSBOs -- so the
// sequence is a property of each kernel, and `VfxCountUboBlockMarkers` pins its LENGTH at build time (a
// `.glsl` that gained or lost a marker fails the build instead of splicing the wrong text). A
// PERMUTATION cannot move a descriptor slot either: `binding = N` is baked inside each generated text,
// and these declarations are independent file-scope globals, so the only ordering constraint is "a block
// precedes its first use" -- true of every marker position, because each marker sits exactly where the
// declaration used to be and every use of a block already followed it.

/// @brief The ONE line a `.glsl` leaves where it used to declare a parameter block by hand.
inline constexpr std::string_view KVfxUboBlockMarker = "//@MAHO_UBO_BLOCK@";

/// @brief How many `KVfxUboBlockMarker` occurrences `Source` carries.
///
/// `constexpr` on purpose: the marker count of an embedded kernel is a BUILD-time fact, so the
/// `static_assert`s below pin it instead of leaving it to a run-time scan.
[[nodiscard]] constexpr std::size_t VfxCountUboBlockMarkers(std::string_view Source) noexcept
{
	std::size_t Count = 0u;
	for (std::size_t At = Source.find(KVfxUboBlockMarker); At != std::string_view::npos;
		At = Source.find(KVfxUboBlockMarker, At + KVfxUboBlockMarker.size()))
	{
		++Count;
	}
	return Count;
}

/// @brief ONE generated block of a kernel's marker sequence: its text, and how it names its slot.
struct FVfxKernelBlock
{
	/// @brief The generated `K<Prefix>BlockGlsl` -- the whole declaration, spliced verbatim.
	std::string_view Glsl = {};

	/// @brief `true` for the emitter block only: its `.block` spells `binding = GD_UBO_BINDING`.
	///
	/// The six storage blocks carry a LITERAL `binding` in their `.block` (so their generated text names
	/// `12 .. 17`, and the C++ reads the SAME numbers back as `K<Prefix>Binding`), and the push constant
	/// is not descriptor-backed at all -- so neither of them involves a macro. The `#undef` is what lets
	/// ONE assembled source declare a macro-named slot next to literal ones, exactly the pattern
	/// `GPUDrivenShaders.h` established for its two uniform blocks.
	bool bSpellsUboBinding = false;
};

/// @brief The blocks `KVfxSimulateGlsl` declares, in its `//@MAHO_UBO_BLOCK@` source order.
inline constexpr std::array<FVfxKernelBlock, 7> KVfxSimulateGlslBlocks = {{
	{ VfxDetail::KVfxEmitterBlockGlsl, true },
	{ VfxDetail::KVfxParticleBufferBlockGlsl, false },
	{ VfxDetail::KVfxAliveIndexBufferBlockGlsl, false },
	{ VfxDetail::KVfxAliveCountBufferBlockGlsl, false },
	{ VfxDetail::KVfxSortKeyBufferBlockGlsl, false },
	{ VfxDetail::KVfxSortedIndexBufferBlockGlsl, false },
	{ VfxDetail::KVfxDrawArgsBufferBlockGlsl, false },
}};

/// @brief The blocks `KVfxSortKeyGenGlsl` declares, in its `//@MAHO_UBO_BLOCK@` source order.
///
/// The push constant comes FIRST here because the kernel needs `Pass.SortCapacity` before it reads
/// anything else, and a push constant must be declared before its first use like any other block.
inline constexpr std::array<FVfxKernelBlock, 8> KVfxSortKeyGenGlslBlocks = {{
	{ VfxDetail::KVfxSortPassBlockGlsl, false },
	{ VfxDetail::KVfxEmitterBlockGlsl, true },
	{ VfxDetail::KVfxParticleBufferBlockGlsl, false },
	{ VfxDetail::KVfxAliveIndexBufferBlockGlsl, false },
	{ VfxDetail::KVfxAliveCountBufferBlockGlsl, false },
	{ VfxDetail::KVfxSortKeyBufferBlockGlsl, false },
	{ VfxDetail::KVfxSortedIndexBufferBlockGlsl, false },
	{ VfxDetail::KVfxDrawArgsBufferBlockGlsl, false },
}};

/// @brief The blocks `KVfxBitonicSortGlsl` declares, in its `//@MAHO_UBO_BLOCK@` source order.
///
/// No emitter block: the compare-exchange stage reads the push constant, the two sort arrays and the
/// descriptor-set companions only, so its list is one shorter than the two particle kernels'.
inline constexpr std::array<FVfxKernelBlock, 7> KVfxBitonicSortGlslBlocks = {{
	{ VfxDetail::KVfxSortPassBlockGlsl, false },
	{ VfxDetail::KVfxParticleBufferBlockGlsl, false },
	{ VfxDetail::KVfxAliveIndexBufferBlockGlsl, false },
	{ VfxDetail::KVfxAliveCountBufferBlockGlsl, false },
	{ VfxDetail::KVfxSortKeyBufferBlockGlsl, false },
	{ VfxDetail::KVfxSortedIndexBufferBlockGlsl, false },
	{ VfxDetail::KVfxDrawArgsBufferBlockGlsl, false },
}};

/// @brief The blocks `KVfxDrawIndirectArgsGlsl` declares, in its `//@MAHO_UBO_BLOCK@` source order.
inline constexpr std::array<FVfxKernelBlock, 3> KVfxDrawIndirectArgsGlslBlocks = {{
	{ VfxDetail::KVfxEmitterBlockGlsl, true },
	{ VfxDetail::KVfxAliveCountBufferBlockGlsl, false },
	{ VfxDetail::KVfxDrawArgsBufferBlockGlsl, false },
}};

/// @brief **DIAGNOSTIC-ONLY** -- the pre-F2 marker splice, retained as the byte-level ORACLE of the
///        migration (`Samples/Sandbox/Private/B5_VfxTests.h`), and the code the desc section below
///        replaces.
///
/// It replaces a kernel's `//@MAHO_UBO_BLOCK@` markers, in source order, with generated blocks: for the
/// emitter block the replacement is `#undef GD_UBO_BINDING` / `#define GD_UBO_BINDING <slot>` followed by
/// `KVfxEmitterBlockGlsl` (the macro is how that `.block` names its slot -- the generated text spells
/// `binding = GD_UBO_BINDING`), and every other block names its slot inside its own text.
///
/// WHY IT STAYS, VERBATIM: the production path is now `AssembleShaderProgram(KVfx...ProgramDesc)` (see
/// section 5b), and "the migration changed no shader text" is only REVIEWABLE if the code it replaced is
/// still here to be compared against byte for byte. It has no production caller; the two remaining ones
/// are `Samples/Sandbox/Private/B5_VfxTests.h` (the reconciliation) and `Wave2B_GpuVfxTests.h` (which
/// asserts on the assembled bytes). As an `inline` function it costs the shipped binary nothing.
///
/// Every fact the pre-F2 code stated in prose is preserved: a marker left over (more `.glsl` markers than
/// the list has texts) or exhausted (fewer) is FATAL at source-assembly time instead of a `glslang` error
/// that reads like a GLSL bug on the first frame that needs the kernel, because the marker is the ONLY
/// thing that fixes WHERE a declaration sits.
///
/// @param Kernel the embedded `.glsl` bytes of one kernel.
/// @param Blocks the generated blocks that kernel declares, in marker order.
/// @return the assembled source -- the byte-for-byte ORACLE of `BuildVfxKernelSource` (it has no
///         production caller: what `FVfxGpuPipeline::Initialize` acquires is the desc-built source).
/// @note DIAGNOSTIC-ONLY. Removal criterion: the batch that deletes the `//@MAHO_UBO_BLOCK@` lines from
///       the `.glsl` files deletes this function together with `KVfxUboBlockMarker` and
///       `VfxCountUboBlockMarkers`, and the descs become flat initializer lists.
[[nodiscard]] inline std::string BuildVfxKernelSourceLegacy(std::string_view Kernel,
	std::span<const FVfxKernelBlock> Blocks)
{
	std::string Source{ Kernel };
	for (const FVfxKernelBlock& Block : Blocks)
	{
		const std::size_t At = Source.find(KVfxUboBlockMarker);
		MAHO_CHECKF(At != std::string::npos,
			"a VFX kernel declares MORE parameter blocks than its generated-block list has texts: a "
			".glsl carries a '//@MAHO_UBO_BLOCK@' marker that no builder splices");
		if (At == std::string::npos)
		{
			// Unreachable: `MAHO_CHECKF` terminates in a checked build and the `static_assert`s below
			// prove the counts match. Returning the half-assembled source keeps this a total function in
			// a shipping build (the shader then fails to compile, loudly, instead of the process reading
			// a string that silently lacks a declaration).
			return Source;
		}

		std::string Replacement;
		Replacement.reserve(Block.Glsl.size() + 64u);
		if (Block.bSpellsUboBinding)
		{
			Replacement.append("#undef GD_UBO_BINDING\n#define GD_UBO_BINDING ");
			Replacement.append(std::to_string(KVfxGpuEmitterUniformBinding));
			Replacement.append("\n");
		}
		Replacement.append(Block.Glsl);
		Source.replace(At, KVfxUboBlockMarker.size(), Replacement);
	}
	MAHO_CHECKF(Source.find(KVfxUboBlockMarker) == std::string::npos,
		"a VFX kernel carries MORE '//@MAHO_UBO_BLOCK@' markers than its generated-block list splices: "
		"every marker must be matched by exactly one generated text");
	return Source;
}

// The marker count is a COMPILE-TIME property of every kernel: a `.glsl` whose declaration was deleted
// without leaving the marker -- or whose marker was duplicated -- fails the build of every consumer, not
// the first frame. It is also the number of texts the splice consumes (the DIAGNOSTIC-ONLY
// `BuildVfxKernelSourceLegacy`'s replacement loop, and the `BlockDeclaration` count of the desc built in
// section 5b), so this is what proves neither path can run out of markers nor leave one behind.
static_assert(VfxCountUboBlockMarkers(KVfxSimulateGlsl) == KVfxSimulateGlslBlocks.size()
		&& VfxCountUboBlockMarkers(KVfxSortKeyGenGlsl) == KVfxSortKeyGenGlslBlocks.size()
		&& VfxCountUboBlockMarkers(KVfxBitonicSortGlsl) == KVfxBitonicSortGlslBlocks.size()
		&& VfxCountUboBlockMarkers(KVfxDrawIndirectArgsGlsl) == KVfxDrawIndirectArgsGlslBlocks.size(),
	"every VFX kernel keeps EXACTLY one '//@MAHO_UBO_BLOCK@' marker per parameter block it declares "
	"(7 / 8 / 7 / 3 of them), and that line is the ONLY place a generated declaration may be spliced: "
	"one missing means the .glsl lost the position of a declaration, one too many means an ambiguous "
	"splice position");

// What a kernel still spells by hand is its WORKGROUP and -- in the simulate kernel -- its two sampled
// IMAGES: a sampler is an image binding, not a parameter block, so no `.block` describes it. The storage
// band, the emitter block and the sort push constant are NOT searched for here any more: they are
// generated, and their numbers are pinned by the `static_assert`s next to `KVfxGpu*Slot` /
// `KVfxGpuSortPushConstantBytes` above, straight from the `.block` files.
static_assert(KVfxSimulateGlsl.rfind("#version 450", 0) == 0u
		&& KVfxSortKeyGenGlsl.rfind("#version 450", 0) == 0u
		&& KVfxBitonicSortGlsl.rfind("#version 450", 0) == 0u
		&& KVfxDrawIndirectArgsGlsl.rfind("#version 450", 0) == 0u,
	"every particle kernel is GLSL 450 (the version the renderer's shaderc bridge targets)");
static_assert(KVfxSimulateGlsl.find("binding = 4") != std::string_view::npos
		&& KVfxSimulateGlsl.find("binding = 5") != std::string_view::npos,
	"the simulate kernel declares both sampled textures by hand (Set 0 bindings 4 and 5) -- the only "
	"bindings this plugin still spells in GLSL");
static_assert(KVfxSortKeyGenGlsl.find("local_size_x = 64") != std::string_view::npos
		&& KVfxBitonicSortGlsl.find("local_size_x = 64") != std::string_view::npos
		&& KVfxDrawIndirectArgsGlsl.find("local_size_x = 1") != std::string_view::npos,
	"the particle dispatch contract stays 64 threads per group, except the single-threaded args pass");

// =============================================================================================
// 5. The standard soft-particle fragment snippet
// =============================================================================================

/// @brief The fragment-stage half of `FVfxEmitterDesc::SoftParticleDepthFadeDistance`.
///
/// Paste it into a particle fragment shader AFTER the scene depth has been bound to the SAME slot the
/// compute pass uses (`KVfxSceneDepthSlot`, i.e. `layout(set = 0, binding = 5) uniform sampler2D`), and
/// multiply the particle's alpha by the returned factor:
///
/// @code
///   float SceneDepth = texture(VfxSceneDepth, gl_FragCoord.xy * InvViewportSize).r; // LINEAR view depth
///   float Factor     = VfxSoftParticleDepthFade(SceneDepth, ParticleViewDepth, SoftFadeDistance);
///   FragColor        = vec4(Color.rgb, Color.a * Factor);
/// @endcode
///
/// Why a snippet and not a compiled pipeline: the fragment stage needs the caller's own vertex stage,
/// blend state and render target, while the DEPTH CONVENTION is the only part that must not drift from
/// the compute pass -- and that convention is entirely captured by these nine lines (linear view depth,
/// fade over `FadeDistance` metres, hard edge when the distance is zero).
#include "Shaders/KVfxSoftParticleFragmentGlsl.glsl.h"

/// @brief Marker `KVfxSoftParticleFragmentGlsl` MUST contain (the fade really clamps at the surface).
inline constexpr std::string_view KVfxSoftParticleFragmentMarker = "clamp(Delta / FadeDistance";

// =============================================================================================
// 5b. F2 -- the FOUR kernels and the soft-particle snippet as `FShaderProgramDesc` (batch B5)
// =============================================================================================
//
// WHAT THIS REPLACES. Before F2 every kernel was a `std::string` built by a text search: `Source =
// Kernel`, then one `Source.find("//@MAHO_UBO_BLOCK@")` + `Source.replace(...)` per generated block. The
// position of a declaration was therefore a FACT ABOUT THE TEXT, rediscovered on every call, and the
// `#version` banner plus the `#undef` / `#define GD_UBO_BINDING` pair were spelled by the splice itself.
//
// After F2 a kernel is DATA -- one `FShaderProgramDesc` (`Render/ShaderProgramDesc.h`) whose ordered part
// list IS the byte order:
//
//   * `MakeMarkedProgramParts(..., /*bFirstSliceIsPreamble=*/true)` performs the marker-to-part
//     conversion ONCE, at COMPILE time: the first slice (which starts with `#version 450\n`) becomes the
//     ONE `Preamble` part, each marker becomes a `BlockDeclaration` part AT ITS POSITION, and every byte
//     around it is kept verbatim in the slices;
//   * the assembler (`AssembleShaderProgram`) walks that list. It has no `find`, no `replace` and no
//     count, so it cannot splice a declaration into an ambiguous position and it cannot emit a second
//     `#version`;
//   * the emitter block is the ONE `std140` block whose generated text spells `binding =
//     GD_UBO_BINDING`, so its `BlockDeclaration` carries the token `KVfxGpuEmitterBindingToken` and the
//     assembler emits `#undef GD_UBO_BINDING` / `#define GD_UBO_BINDING 0` before it -- byte for byte
//     what `BuildVfxKernelSourceLegacy` does. The six storage blocks and the push constant bake a
//     LITERAL `binding` into their own text, so their parts carry NO token.
//
// BYTE-IDENTICAL, AND PROVEN SO. `BuildVfxKernelSourceLegacy` above is the pre-F2 body kept VERBATIM;
// `Samples/Sandbox/Private/B5_VfxTests.h` assembles all four kernels BOTH ways (static desc and dynamic
// `BuildVfxKernelSource`) and asserts the strings, their lengths and their SHA-256 digests agree, that no
// `//@MAHO_UBO_BLOCK@` marker survives, and that the assembled text carries exactly ONE `#version`.
//
// TRANSITIONAL BOUNDARY (the ONLY one, and it dies with the markers): the `.glsl` files still leave a
// `//@MAHO_UBO_BLOCK@` line where each declaration used to sit, because this batch may not edit them. The
// marker scan below therefore happens at desc-CONSTRUCTION time and its output is the part table the
// assembler traverses -- from then on nothing searches anything.

/// @brief The PREPROCESSOR token the emitter block's `binding` resolves to, as a COMPILE-TIME string.
///
/// A `.glsl` spells `binding = GD_UBO_BINDING`, and the assembler emits `#define GD_UBO_BINDING <token>`
/// from this value. It is a `constexpr` string view rather than a `std::string_view` built by
/// `std::to_string` because a `FShaderProgramPart` inside a `constexpr` desc has to own a view onto a
/// static literal; the run-time builder (`BuildVfxKernelSource` below) builds the SAME token with
/// `std::to_string(KVfxGpuEmitterUniformBinding)` so the two paths cannot drift by construction of the
/// constant, and `B5_VfxTests.h` compares their assembled bytes.
inline constexpr std::string_view KVfxGpuEmitterBindingToken = "0";

// The token above is a LITERAL, so the slot it names is pinned here instead of being restated in four
// descs: `KVfxGpuEmitterUniformBinding` is the number `BindPassResources` binds
// (`Commands.BindUniformBuffer`), the number the pipeline layout declares and the number the run-time
// builder formats. If it ever moved, this assert breaks the build instead of silently emitting
// `#define GD_UBO_BINDING 0` for a block that is bound at another slot.
static_assert(KVfxGpuEmitterUniformBinding == 0u && KVfxGpuEmitterBindingToken == "0",
	"the compile-time `BlockDeclaration` token of the emitter block must BE the decimal spelling of "
	"`KVfxGpuEmitterUniformBinding` (currently \"0\"): the descs are `constexpr`, so they carry the "
	"literal, while `BuildVfxKernelSource` formats the constant with `std::to_string` -- these two must "
	"name the same descriptor slot or the assembler would define `GD_UBO_BINDING` twice differently");

/// @brief Converts ONE kernel's `(glsl, bSpellsUboBinding)` manifest into the assembler's block parts.
///
/// `constexpr`, so the block parts of every static desc are a BUILD-time table: the `bSpellsUboBinding`
/// flag becomes the `Binding` token (the emitter block) or an empty `Binding` (the six storage blocks and
/// the push constant, which name their slot inside their own generated text), exactly as the pre-F2
/// splice decided it per block.
/// @param Blocks the kernel's generated blocks, IN MARKER ORDER.
template <std::size_t BlockCount>
[[nodiscard]] constexpr std::array<FShaderProgramPart, BlockCount> VfxMakeKernelBlockParts(
	const std::array<FVfxKernelBlock, BlockCount>& Blocks) noexcept
{
	std::array<FShaderProgramPart, BlockCount> Parts{};
	for (std::size_t Index = 0u; Index < BlockCount; ++Index)
	{
		// The emitter block is the ONE declaration that names its slot through the macro; every other
		// block carries a literal `binding` in its generated text and must NOT get an `#undef`/`#define`
		// pair -- that is what keeps this a byte-for-byte copy of the old replacement.
		Parts[Index] = Blocks[Index].bSpellsUboBinding
			? BlockPart(Blocks[Index].Glsl, KVfxGpuEmitterBindingToken)
			: BlockPart(Blocks[Index].Glsl);
	}
	return Parts;
}

// The four block manifests above are the `.block`-generated declarations of each kernel; these are the
// `BlockDeclaration` parts the assembler consumes, in the same order.
inline constexpr auto KVfxSimulateProgramBlockParts =
	VfxMakeKernelBlockParts(KVfxSimulateGlslBlocks);
inline constexpr auto KVfxSortKeyGenProgramBlockParts =
	VfxMakeKernelBlockParts(KVfxSortKeyGenGlslBlocks);
inline constexpr auto KVfxBitonicSortProgramBlockParts =
	VfxMakeKernelBlockParts(KVfxBitonicSortGlslBlocks);
inline constexpr auto KVfxDrawIndirectArgsProgramBlockParts =
	VfxMakeKernelBlockParts(KVfxDrawIndirectArgsGlslBlocks);

// THE PART TABLES. `bFirstSliceIsPreamble = true` is the one-step conversion for a COMPLETE single-file
// `.glsl` that starts with `#version 450\n` (the form all four kernels ship): slice 0 -- the banner plus
// the workgroup / sampler prologue up to the first marker -- becomes the ONE `Preamble`, each marker
// becomes its `BlockDeclaration`, and the tail closes the list. The count is `2 * blocks + 1`, which is
// an arithmetic identity of the primitive, not an opinion.
inline constexpr auto KVfxSimulateProgramParts = MakeMarkedProgramParts(KVfxSimulateGlsl,
	KVfxSimulateProgramBlockParts, /*bFirstSliceIsPreamble=*/true);
inline constexpr auto KVfxSortKeyGenProgramParts = MakeMarkedProgramParts(KVfxSortKeyGenGlsl,
	KVfxSortKeyGenProgramBlockParts, /*bFirstSliceIsPreamble=*/true);
inline constexpr auto KVfxBitonicSortProgramParts = MakeMarkedProgramParts(KVfxBitonicSortGlsl,
	KVfxBitonicSortProgramBlockParts, /*bFirstSliceIsPreamble=*/true);
inline constexpr auto KVfxDrawIndirectArgsProgramParts = MakeMarkedProgramParts(
	KVfxDrawIndirectArgsGlsl, KVfxDrawIndirectArgsProgramBlockParts, /*bFirstSliceIsPreamble=*/true);

/// @brief THE description of pass 1: spawn + simulate + collide + atomic alive compaction.
inline constexpr FShaderProgramDesc KVfxSimulateProgramDesc = {
	"VFX.Simulate", EShaderStageType::Compute, KVfxSimulateProgramParts };

/// @brief THE description of pass 2a: 32-bit sort key + payload generation.
inline constexpr FShaderProgramDesc KVfxSortKeyGenProgramDesc = {
	"VFX.SortKeyGen", EShaderStageType::Compute, KVfxSortKeyGenProgramParts };

/// @brief THE description of pass 2b: one bitonic compare-exchange stage.
inline constexpr FShaderProgramDesc KVfxBitonicSortProgramDesc = {
	"VFX.BitonicSort", EShaderStageType::Compute, KVfxBitonicSortProgramParts };

/// @brief THE description of pass 3: draw-indirect-args generation.
inline constexpr FShaderProgramDesc KVfxDrawIndirectArgsProgramDesc = {
	"VFX.DrawIndirectArgs", EShaderStageType::Compute, KVfxDrawIndirectArgsProgramParts };

// ── The BUILD-time proofs of the four descs ───────────────────────────────────────────────────────
//
// Each desc must satisfy the F2 assembly contract AT BUILD TIME, and the marker count of the literal it
// was derived from must be exactly the number of block parts -- otherwise the surplus marker would
// survive inside a slice as a GLSL comment (legal, silent, and wrong).
static_assert(CountShaderBlockMarkers(KVfxSimulateGlsl) == KVfxSimulateProgramBlockParts.size()
		&& CountShaderBlockMarkers(KVfxSortKeyGenGlsl) == KVfxSortKeyGenProgramBlockParts.size()
		&& CountShaderBlockMarkers(KVfxBitonicSortGlsl) == KVfxBitonicSortProgramBlockParts.size()
		&& CountShaderBlockMarkers(KVfxDrawIndirectArgsGlsl)
			== KVfxDrawIndirectArgsProgramBlockParts.size(),
	"the F2 primitive counts the SAME marker line the pre-F2 splice searched for: one '.glsl' marker "
	"per generated declaration, in order, or the part table would splice a block at an ambiguous "
	"position (a surplus marker survives inside a slice as a comment -- legal GLSL, silently wrong)");

static_assert(CheckShaderProgramDesc(KVfxSimulateProgramDesc).IsLegal(),
	"`VFX.Simulate` must satisfy the F2 assembly contract: exactly one `Preamble` carrying the ONE "
	"`#version`, first; every `BlockDeclaration` carrying text; no text spliced twice");
static_assert(CheckShaderProgramDesc(KVfxSortKeyGenProgramDesc).IsLegal(),
	"`VFX.SortKeyGen` must satisfy the F2 assembly contract at BUILD time");
static_assert(CheckShaderProgramDesc(KVfxBitonicSortProgramDesc).IsLegal(),
	"`VFX.BitonicSort` must satisfy the F2 assembly contract at BUILD time");
static_assert(CheckShaderProgramDesc(KVfxDrawIndirectArgsProgramDesc).IsLegal(),
	"`VFX.DrawIndirectArgs` must satisfy the F2 assembly contract at BUILD time");

// The part counts: 1 preamble + (block + slice) per marker + 1 tail == `2 * blocks + 1`, so a block or a
// slice dropped between the manifest and the desc is a build failure, not a shrunken kernel.
static_assert(KVfxSimulateProgramParts.size() == 2u * KVfxSimulateProgramBlockParts.size() + 1u
		&& KVfxSortKeyGenProgramParts.size() == 2u * KVfxSortKeyGenProgramBlockParts.size() + 1u
		&& KVfxBitonicSortProgramParts.size() == 2u * KVfxBitonicSortProgramBlockParts.size() + 1u
		&& KVfxDrawIndirectArgsProgramParts.size()
			== 2u * KVfxDrawIndirectArgsProgramBlockParts.size() + 1u,
	"each kernel's part table must be [Preamble][block][slice] ... [tail]: the count is what proves no "
	"text and no block was dropped while the desc replaced the marker splice");

static_assert(KVfxSimulateProgramParts.size() == 15u && KVfxSortKeyGenProgramParts.size() == 17u
		&& KVfxBitonicSortProgramParts.size() == 15u && KVfxDrawIndirectArgsProgramParts.size() == 7u,
	"the four kernels declare 7 / 8 / 7 / 3 generated blocks, i.e. 15 / 17 / 15 / 7 parts -- the "
	"numbers the batch report accounts for (25 `BlockDeclaration` parts in total)");

// The emitter block lands at the index its marker occupies, and it is the ONLY part of its kernel that
// carries a slot token: `VFX.Simulate` / `VFX.DrawIndirectArgs` put it first (part 1), `VFX.SortKeyGen`
// second (part 3, after the push constant), and the bitonic stage declares no emitter block at all.
static_assert(KVfxSimulateProgramParts[1].Type == EShaderProgramPartType::BlockDeclaration
		&& KVfxSimulateProgramParts[1].Binding == KVfxGpuEmitterBindingToken
		&& KVfxSimulateProgramParts[1].Text == std::string_view(VfxDetail::KVfxEmitterBlockGlsl),
	"`VFX.Simulate` declares the emitter block at part 1, bound through `GD_UBO_BINDING` -- the "
	"assembler emits `#undef`/`#define` before it, byte for byte what the pre-F2 splice did");
static_assert(KVfxSortKeyGenProgramParts[3].Type == EShaderProgramPartType::BlockDeclaration
		&& KVfxSortKeyGenProgramParts[3].Binding == KVfxGpuEmitterBindingToken
		&& KVfxSortKeyGenProgramParts[1].Binding.empty(),
	"`VFX.SortKeyGen` declares the sort push constant at part 1 (NO token: a push constant is not "
	"descriptor-backed) and the emitter block at part 3");
static_assert(KVfxDrawIndirectArgsProgramParts[1].Type == EShaderProgramPartType::BlockDeclaration
		&& KVfxDrawIndirectArgsProgramParts[1].Binding == KVfxGpuEmitterBindingToken,
	"`VFX.DrawIndirectArgs` declares the emitter block at part 1");
static_assert(KVfxBitonicSortProgramParts[1].Binding.empty()
		&& KVfxBitonicSortProgramParts[1].Type == EShaderProgramPartType::BlockDeclaration,
	"`VFX.BitonicSort` declares NO emitter block, so none of its parts carries a slot token");

// The `Preamble` of every kernel is slice 0 of its literal, so `#version` is byte 0.
static_assert(KVfxSimulateProgramParts[0].Type == EShaderProgramPartType::Preamble
		&& KVfxSortKeyGenProgramParts[0].Type == EShaderProgramPartType::Preamble
		&& KVfxBitonicSortProgramParts[0].Type == EShaderProgramPartType::Preamble
		&& KVfxDrawIndirectArgsProgramParts[0].Type == EShaderProgramPartType::Preamble,
	"`bFirstSliceIsPreamble = true` makes slice 0 the ONE `Preamble` part of each kernel, which is what "
	"keeps `#version 450` the first token glslang sees");

/// @brief Assembles one VFX kernel from its description -- the RENDERER's assembler, and nothing else.
///
/// This is the production entry point of the plugin's compute kernels: it converts the kernel's
/// `(glsl, bSpellsUboBinding)` manifest into `BlockDeclaration` parts (see `VfxMakeKernelBlockParts`),
/// lets `AppendMarkedProgramParts` place each of them at its marker, and hands the resulting part list to
/// `AssembleShaderProgram`. There is no `find`, no `replace` and no `#version` in this function: the
/// bytes are decided by the part list and by the contract the desc passed.
///
/// The static descs above are the SAME composition for the four kernels this plugin ships, and they are
/// what `FVfxGpuPipeline::Initialize` compiles; this dynamic form exists because the function is also the
/// public contract of the header (a consumer -- and `Samples/Sandbox/Private/Wave2B_GpuVfxTests.h` --
/// may pass any kernel and its manifest). The two paths are reconciled byte for byte by
/// `B5_VfxTests.h`.
///
/// @param Kernel the embedded `.glsl` bytes of one kernel (it carries one `//@MAHO_UBO_BLOCK@` marker per
///               generated block, and starts with `#version 450\n`).
/// @param Blocks the generated blocks that kernel declares, IN MARKER ORDER.
/// @return the assembled source, ready for `IShaderProgramLibrary::AcquireGlslStage`.
[[nodiscard]] inline std::string BuildVfxKernelSource(std::string_view Kernel,
	std::span<const FVfxKernelBlock> Blocks)
{
	// The slot the emitter block is bound through, formatted exactly as the `constexpr`
	// `KVfxGpuEmitterBindingToken` spells it (a `static_assert` above pins the two together). Declared
	// BEFORE the parts on purpose: every `BlockPart` below holds a `string_view` INTO this string, so it
	// must outlive the parts AND the assembly below (locals are destroyed in reverse order).
	const std::string BindingToken = std::to_string(KVfxGpuEmitterUniformBinding);

	std::vector<FShaderProgramPart> BlockParts;
	BlockParts.reserve(Blocks.size());
	for (const FVfxKernelBlock& Block : Blocks)
	{
		BlockParts.push_back(Block.bSpellsUboBinding ? BlockPart(Block.Glsl, BindingToken)
													 : BlockPart(Block.Glsl));
	}

	std::vector<FShaderProgramPart> Parts;
	AppendMarkedProgramParts(Parts, Kernel, BlockParts, /*bFirstSliceIsPreamble=*/true);

	const FShaderProgramDesc Desc{ "VFX.Kernel", EShaderStageType::Compute, Parts };
	return AssembleShaderProgram(Desc);
}

// ── The soft-particle snippet as a FRAGMENT desc ──────────────────────────────────────────────────
//
// `KVfxSoftParticleFragmentGlsl` is a FUNCTION SNIPPET a caller's fragment stage pastes in after its own
// prologue: it has no `#version` (the consumer owns the directive), no marker and no block. It is
// therefore the FRAGMENT form of the contract -- `CheckShaderFragmentDesc` / `AssembleShaderFragment` --
// not the Complete one, and describing it is what turns "this snippet can never carry a second
// `#version`" into a build-time fact instead of a promise in a docstring.
inline constexpr auto KVfxSoftParticleFragmentParts = MakeSourceParts(KVfxSoftParticleFragmentGlsl);

/// @brief THE description of the standard soft-particle depth-fade snippet (a fragment, not a program).
inline constexpr FShaderProgramDesc KVfxSoftParticleFragmentDesc = {
	"VFX.SoftParticleFragment", EShaderStageType::Fragment, KVfxSoftParticleFragmentParts };

static_assert(CountShaderBlockMarkers(KVfxSoftParticleFragmentGlsl) == 0u
		&& CountVersionDirectives(KVfxSoftParticleFragmentGlsl) == 0u,
	"the soft-particle snippet is a FRAGMENT: no block marker and no `#version` (the consumer's "
	"`Preamble` owns the directive, and a snippet that carried one would splice a directive into the "
	"MIDDLE of that consumer's stage)");
static_assert(CheckShaderFragmentDesc(KVfxSoftParticleFragmentDesc).IsLegal(),
	"`VFX.SoftParticleFragment` must satisfy the FRAGMENT assembly contract: no `Preamble` part, no "
	"`#version` anywhere, at least one part, no text twice");

// =============================================================================================
// 6. The CPU twin (the oracle a GPU run is graded against)
// =============================================================================================

/// @brief Optional CPU-side collision probe for the software twin (the GPU samples real textures).
///
/// `SampleSdf` answers the signed distance in metres and writes the outward normal; `SampleDepth`
/// answers the LINEAR view depth at a `[0,1]` screen position. A null pointer disables that resolver, so
/// the CPU twin can reproduce any subset of `EVfxGpuCollisionFlagType` the caller can describe.
struct FVfxGpuCpuCollisionProbe
{
	using FSdfFn   = float (*)(void* UserData, const FVec3& WorldPos, FVec3& OutNormal);
	using FDepthFn = float (*)(void* UserData, float U, float V);

	FSdfFn   SampleSdf      = nullptr;
	FDepthFn SampleDepth    = nullptr;
	void*    SdfUserData    = nullptr;
	void*    DepthUserData  = nullptr;
};

/// @brief The CPU twin of `VfxSpawnParticle`: same RNG stream, same draws, same order.
[[nodiscard]] inline FGpuVfxParticle VfxSpawnParticleCpu(std::uint32_t Index,
	const FGpuVfxEmitterUniform& Uniform) noexcept
{
	std::uint32_t Rng = VfxGpuSpawnState(Index, Uniform.Seed);

	const float CosMax   = std::cos(std::clamp(Uniform.Shape.Z, 0.0f, KPi));
	const float CosTheta = CosMax + (1.0f - CosMax) * VfxRandomUnit(Rng);
	const float SinTheta = std::sqrt(std::max(0.0f, 1.0f - CosTheta * CosTheta));
	const float Phi      = KTwoPi * VfxRandomUnit(Rng);
	const FVec3 Direction{ SinTheta * std::cos(Phi), CosTheta, SinTheta * std::sin(Phi) };

	const float Speed     = VfxRandomRange(Rng, Uniform.LifetimeSpeed.Z, Uniform.LifetimeSpeed.W);
	const float Lifetime  = std::max(
		VfxRandomRange(Rng, Uniform.LifetimeSpeed.X, Uniform.LifetimeSpeed.Y), 1.0e-4f);
	const float SeedUnit  = VfxRandomUnit(Rng);

	FGpuVfxParticle Particle;
	Particle.Position = FVec3{ Uniform.Origin.X, Uniform.Origin.Y, Uniform.Origin.Z };
	Particle.Age      = 0.0f;
	Particle.Velocity = Direction * Speed;
	Particle.Size     = Uniform.Shape.X;
	Particle.Color    = Uniform.ColorStart;
	Particle.Lifetime = Lifetime;
	Particle.Rotation = 0.0f;
	Particle.SeedUnit = SeedUnit;
	Particle.Alive    = KVfxParticleAliveValue;
	return Particle;
}

/// @brief The CPU twin of one `KVfxSimulateGlsl` step for ONE particle (the age/dead/integrate order).
///
/// A dead particle is returned un-integrated with `Flags == 0`, exactly like the kernel's early-out. A
/// particle that is alive integrates, collides (plane / SDF through the probe) and lerps its size and
/// colour by age fraction. Depth collision is GPU-only by construction: it needs the sampled depth
/// buffer, which a CPU oracle deliberately does not own.
[[nodiscard]] inline FGpuVfxParticle VfxSimulateParticleCpu(const FGpuVfxParticle& Input,
	const FGpuVfxEmitterUniform& Uniform, const FVfxGpuCpuCollisionProbe& Probe = {}) noexcept
{
	FGpuVfxParticle Particle = Input;

	const float DeltaSeconds = std::max(Uniform.Timing.X, 0.0f);
	const float Age = Particle.Age + DeltaSeconds;
	const bool  bAlive = (Particle.Lifetime > 0.0f) && (Age < Particle.Lifetime);
	if (!bAlive)
	{
		Particle.Alive = KVfxParticleDeadValue;
		return Particle;
	}

	FVec3 Position = Particle.Position;
	FVec3 Velocity = Particle.Velocity;

	Velocity += FVec3{ Uniform.Gravity.X, Uniform.Gravity.Y, Uniform.Gravity.Z } * DeltaSeconds;
	if ((Uniform.Flags & KVfxEmitterFlagCurlNoise) != 0u && Uniform.Timing.Z != 0.0f)
	{
		const float Phase = Particle.SeedUnit * KTwoPi + Uniform.Timing.Y * KVfxGpuNoiseTimeScale;
		Velocity += VfxGpuCurlNoiseCpu(Position, Phase) * (Uniform.Timing.Z * DeltaSeconds);
	}
	Velocity *= 1.0f / (1.0f + std::max(Uniform.Timing.W, 0.0f) * DeltaSeconds);
	Position += Velocity * DeltaSeconds;

	const float Radius = std::max(Particle.Size * 0.5f, 1.0e-3f);

	if ((Uniform.CollisionFlags & VfxGpuCollisionFlags(EVfxGpuCollisionFlagType::Plane)) != 0u)
	{
		FVec3 Normal{ Uniform.CollisionPlane.X, Uniform.CollisionPlane.Y, Uniform.CollisionPlane.Z };
		Normal = (Normal + FVec3{ 0.0f, 1.0e-6f, 0.0f }).Normalized();
		const float Distance = Position.Dot(Normal) - Uniform.CollisionPlane.W;
		if (Distance < Radius)
		{
			Position += Normal * (Radius - Distance);
			const float NormalVelocity = Velocity.Dot(Normal);
			if (NormalVelocity < 0.0f)
			{
				Velocity -= Normal
					* ((1.0f + std::clamp(Uniform.Shape.W, 0.0f, 1.0f)) * NormalVelocity);
			}
		}
	}

	if ((Uniform.CollisionFlags & VfxGpuCollisionFlags(EVfxGpuCollisionFlagType::Sdf)) != 0u
		&& Probe.SampleSdf != nullptr)
	{
		FVec3       Normal{ 0.0f, 1.0f, 0.0f };
		const float Distance = Probe.SampleSdf(Probe.SdfUserData, Position, Normal);
		if (Distance < Radius && Normal.LengthSq() > 1.0e-8f)
		{
			const FVec3 UnitNormal = Normal.Normalized();
			Position += UnitNormal * (Radius - Distance);
			const float NormalVelocity = Velocity.Dot(UnitNormal);
			if (NormalVelocity < 0.0f)
			{
				Velocity -= UnitNormal
					* ((1.0f + std::clamp(Uniform.Shape.W, 0.0f, 1.0f)) * NormalVelocity);
			}
		}
	}

	const float AgeFraction = std::clamp(Age / Particle.Lifetime, 0.0f, 1.0f);
	Particle.Position  = Position;
	Particle.Velocity  = Velocity;
	Particle.Age       = Age;
	Particle.Size      = Uniform.Shape.X + (Uniform.Shape.Y - Uniform.Shape.X) * AgeFraction;
	Particle.Color     = Uniform.ColorStart + (Uniform.ColorEnd - Uniform.ColorStart) * AgeFraction;
	Particle.Rotation  = Particle.Rotation + DeltaSeconds * 0.5f;
	Particle.Alive     = KVfxParticleAliveValue;
	return Particle;
}

// =============================================================================================
// 7. The pipeline description and the context
// =============================================================================================

/// @brief The capacity a `FVfxGpuPipeline` is created with (every buffer is sized from it once).
struct FVfxGpuPipelineDesc
{
	/// @brief Particle slots this pipeline owns (`1 .. KVfxGpuMaxParticles`).
	std::uint32_t MaxParticles = 65536u;

	/// @brief Diagnostics name (pipeline / buffer labels).
	std::string_view DebugName = "Maho.VfxGpuPipeline";

	/// @brief Optional SDF volume (`R8_UNorm`, 3D, `Sampled`). When invalid, a 1x1x1 `+far` fallback is
	///        created so the descriptor is always legal and SDF collision simply reports "no surface".
	FRHITextureHandle SdfTexture{};

	/// @brief Optional linear scene depth (`R32_SFloat`, 2D, `Sampled`). When invalid, a 1x1 `1e9`
	///        fallback is created (depth collision never triggers and soft particles never fade).
	FRHITextureHandle SceneDepthTexture{};
};

/// @brief The 16-byte push constant the two sort kernels read (`RecordSort` pushes it per stage).
struct FGpuVfxSortPass
{
	std::uint32_t K            = 0u; ///< bitonic block size (`k`); unused by the key-gen pass
	std::uint32_t J            = 0u; ///< bitonic compare distance (`j`); unused by the key-gen pass
	std::uint32_t SortCapacity = 0u; ///< the padded power-of-two array length
	std::uint32_t TieBreakBits = 0u; ///< low key bits reserved for the particle index
};

static_assert(sizeof(FGpuVfxSortPass) == KVfxGpuSortPushConstantBytes,
	"the sort push constant is exactly the 16 bytes the pipeline layout declares");
// The push constant is generated since `Shaders/Blocks/VfxSortPassBlock.block` exists, so every member
// is pinned against the SAME `layout(offset = N)` the two sort kernels compile against -- the GPU's
// answer against the compiler's own `offsetof`.
static_assert(offsetof(FGpuVfxSortPass, K) == VfxDetail::KVfxSortPassOffset_K
		&& offsetof(FGpuVfxSortPass, J) == VfxDetail::KVfxSortPassOffset_J
		&& offsetof(FGpuVfxSortPass, SortCapacity) == VfxDetail::KVfxSortPassOffset_SortCapacity
		&& offsetof(FGpuVfxSortPass, TieBreakBits) == VfxDetail::KVfxSortPassOffset_TieBreakBits,
	"every FGpuVfxSortPass member sits on the offset Shaders/Blocks/VfxSortPassBlock.block generated "
	"(the same number the push constant declaration spells as layout(offset = N))");

/// @brief Owns the six SSBOs, two fallback textures and four compute pipelines of ONE emitter.
///
/// Lifetime: `Initialize` creates GPU objects, `Release` (and the destructor) destroys them. Every handle
/// is the RHI's own 8-byte value, so the context never outlives the device it was created on: release it
/// before uninstalling `RHI`, exactly like every other GPU resource in the engine.
///
/// Frame contract:
/// @code
///   Pipeline.UploadUniform(Uniform, Slot);           // host memcpy into ring slot `Slot` (zero blocking)
///   Pipeline.RecordFrame(*List, Uniform, Slot);      // pass 1 + pass 2 + pass 3, reading slot `Slot`
///   ... bind the caller's graphics pipeline, then:
///   Pipeline.RecordDrawIndirect(*List);              // vkCmdDrawIndexedIndirect, 1 draw
/// @endcode
/// `Slot` is a `KVfxGpuUniformRingSlots`-entry ring: two dispatch chains recorded into ONE submission
/// must use two slots, because the buffer is persistently mapped and would otherwise hold only the last
/// frame's parameters at submit time. A 2-frames-in-flight renderer uses `FrameIndex % 2`.
///
/// `RecordReset` is the extra entry point that re-seeds every slot on the device, so a test (or a looping
/// effect) starts from a byte-identical state without uploading a single particle.
class FVfxGpuPipeline final
{
public:
	/// @brief Kernel order inside `Pipelines` (and the order `Initialize` compiles in).
	///
	/// Declared at the TOP of the class on purpose: it is used in the parameter list of
	/// `InitializeWithSpirv`, and only a *body* (not a parameter list) sees the class as complete.
	enum EKernelIndexType : std::size_t
	{
		KSimulateKernel   = 0, ///< pass 1: spawn + simulate + collide + compact
		KSortKeyGenKernel = 1, ///< pass 2a: sort key + payload
		KBitonicKernel    = 2, ///< pass 2b: one compare-exchange stage
		KDrawArgsKernel   = 3, ///< pass 3: draw-indirect-args generation
		KKernelCount      = 4,
	};

	FVfxGpuPipeline() = default;

	~FVfxGpuPipeline()
	{
		Release();
	}

	FVfxGpuPipeline(const FVfxGpuPipeline&)            = delete;
	FVfxGpuPipeline& operator=(const FVfxGpuPipeline&) = delete;
	FVfxGpuPipeline(FVfxGpuPipeline&&)                 = delete;
	FVfxGpuPipeline& operator=(FVfxGpuPipeline&&)      = delete;

	// ── Lifetime ──────────────────────────────────────────────────────────────────────────────

	/// @brief Acquires the four GLSL 450 kernels through the shader-program library and creates every object.
	/// @param Render Unused since the M1 cut-over: the four stages are acquired from the anonymous
	///        `IShaderProgramLibrary` (`AcquireGlslStage`), so no `IRenderService` entry point is used.
	///        The parameter stays so every existing caller keeps compiling unchanged.
	/// @param OutError Receives a human-readable reason on failure (cleared on success).
	[[nodiscard]] bool Initialize(IRHI& InRHI, IRenderService& Render, const FVfxGpuPipelineDesc& InDesc,
		std::string* OutError = nullptr)
	{
		(void)Render;
		if (OutError != nullptr)
		{
			OutError->clear();
		}
		// Verify the sources BEFORE compiling: a hand-edited kernel that lost its compaction, its
		// compare-exchange or its instance-count store would otherwise compile into a silently inert
		// pass. (The Set 0 bindings are already a compile-time property -- see the `static_assert`s at
		// the top of this header -- so what is checked here is the BEHAVIOUR the CPU relies on.)
		if (KVfxSimulateGlsl.find(KVfxSimulateGlslThreadGroupMarker) == std::string_view::npos
			|| KVfxSimulateGlsl.find(KVfxSimulateGlslCompactionMarker) == std::string_view::npos
			|| KVfxSimulateGlsl.find(KVfxSimulateGlslCollisionMarker) == std::string_view::npos
			|| KVfxSortKeyGenGlsl.find(KVfxSortKeyGenGlslMarker) == std::string_view::npos
			|| KVfxBitonicSortGlsl.find(KVfxBitonicSortGlslMarker) == std::string_view::npos
			|| KVfxDrawIndirectArgsGlsl.find(KVfxDrawArgsGlslMarker) == std::string_view::npos)
		{
			if (OutError != nullptr)
			{
				*OutError = "a particle kernel lost one of its verified markers (thread group / "
							"compaction / collision / sort key / compare-exchange / instance count)";
			}
			return false;
		}

		std::array<std::vector<std::uint32_t>, KKernelCount> Spirv;
		static constexpr std::array<EShaderStageType, KKernelCount> Stages = {
			EShaderStageType::Compute, EShaderStageType::Compute, EShaderStageType::Compute,
			EShaderStageType::Compute };
		// Each stage's DebugName names the PASS, not the index: it is the label of the ShaderDDC entry and
		// of the compiler diagnostic, so a failed kernel is identifiable from the log line alone.
		static constexpr std::array<std::string_view, KKernelCount> KernelNames = {
			"VFX.Simulate", "VFX.SortKeyGen", "VFX.BitonicSort", "VFX.DrawIndirectArgs" };
		// Each source comes from the kernel's `FShaderProgramDesc` (section 5b) -- i.e. from the
		// RENDERER's ONE assembler, never from a raw literal and never from a second append sequence.
		// The descs are `constexpr` and their legality is a `static_assert` in this header, so a kernel
		// that lost the position of a declaration (or gained a second `#version`) fails the BUILD here
		// instead of the first frame. Even the bitonic kernel -- which reads no uniform block and was the
		// one raw literal here -- is desc-driven now: its push constant and its SSBO band are generated
		// from `Shaders/Blocks/*.block` like every other declaration.
		const std::array<std::string, KKernelCount> Sources = {
			AssembleShaderProgram(KVfxSimulateProgramDesc),
			AssembleShaderProgram(KVfxSortKeyGenProgramDesc),
			AssembleShaderProgram(KVfxBitonicSortProgramDesc),
			AssembleShaderProgram(KVfxDrawIndirectArgsProgramDesc) };

		// The library is the anonymous, header-only `IShaderProgramLibrary`: it derives the target platform
		// from the installed device, keys every stage by the content hash of THESE assembled bytes, and
		// answers from the loaded catalog / memory LRU / `/Saved/ShaderDDC` before it ever compiles.
		// A build without the service cannot acquire anything, which is a refusal with a diagnostic rather
		// than a null dereference.
		IShaderProgramLibrary* const ShaderLib = GetShaderProgramLibrary();
		if (ShaderLib == nullptr)
		{
			if (OutError != nullptr)
			{
				*OutError = "the shader-program library service is not installed: no particle kernel "
							"can be acquired (the `ShaderProgram` module must be installed before the "
							"device is used)";
			}
			return false;
		}

		for (std::size_t Index = 0; Index < KKernelCount; ++Index)
		{
			const bool bStageAcquired = ShaderLib->AcquireGlslStage(Sources[Index], Stages[Index],
				KernelNames[Index], Spirv[Index]);
			if (!bStageAcquired || Spirv[Index].empty())
			{
				if (OutError != nullptr)
				{
					*OutError = "a particle compute kernel failed to compile (see the 'ShaderProgram' "
								"log line for the compiler diagnostic)";
				}
				return false;
			}
		}
		return InitializeWithSpirv(InRHI, Spirv, InDesc, OutError);
	}

	/// @brief The same as `Initialize` but with the four SPIR-V blobs already in hand (a pre-baked set).
	[[nodiscard]] bool InitializeWithSpirv(IRHI& InRHI,
		const std::array<std::vector<std::uint32_t>, KKernelCount>& Spirv,
		const FVfxGpuPipelineDesc& InDesc, std::string* OutError = nullptr)
	{
		if (OutError != nullptr)
		{
			OutError->clear();
		}
		const auto Fail = [OutError](const char* Reason) -> bool
		{
			if (OutError != nullptr)
			{
				*OutError = Reason;
			}
			return false;
		};

		Release();

		if (InDesc.MaxParticles == 0u || InDesc.MaxParticles > KVfxGpuMaxParticles)
		{
			return Fail("MaxParticles must be in 1 .. KVfxGpuMaxParticles");
		}
		for (const std::vector<std::uint32_t>& Stage : Spirv)
		{
			if (Stage.empty())
			{
				return Fail("one of the four compute kernels has empty SPIR-V bytecode");
			}
		}

		RHI            = &InRHI;
		MaxParticles   = InDesc.MaxParticles;
		SortCapacity   = VfxGpuSortCapacity(MaxParticles);
		TieBreakBits   = VfxGpuSortTieBreakBits(SortCapacity);
		DebugName      = InDesc.DebugName;

		FRHIBufferDesc ParticleDesc{};
		ParticleDesc.SizeBytes = static_cast<std::uint64_t>(MaxParticles) * sizeof(FGpuVfxParticle);
		ParticleDesc.Usage     = ERHIBufferUsage::Storage | ERHIBufferUsage::TransferSrc;
		ParticleDesc.Memory    = ERHIMemoryUsage::GpuOnly;
		ParticleDesc.DebugName = InDesc.DebugName;
		ParticleBuffer         = RHI->CreateBuffer(ParticleDesc);

		FRHIBufferDesc AliveIndexDesc{};
		AliveIndexDesc.SizeBytes = static_cast<std::uint64_t>(MaxParticles) * sizeof(std::uint32_t);
		AliveIndexDesc.Usage     = ERHIBufferUsage::Storage | ERHIBufferUsage::TransferSrc;
		AliveIndexDesc.Memory    = ERHIMemoryUsage::GpuOnly;
		AliveIndexDesc.DebugName = InDesc.DebugName;
		AliveIndexBuffer         = RHI->CreateBuffer(AliveIndexDesc);

		FRHIBufferDesc AliveCountDesc{};
		AliveCountDesc.SizeBytes = static_cast<std::uint64_t>(KVfxGpuAliveCountWordCount)
			* sizeof(std::uint32_t);
		// `TransferDst` is what makes the device-side `FillBuffer` of the reset legal: the counter is
		// cleared by a GPU command, never by a host readback + upload.
		AliveCountDesc.Usage     = ERHIBufferUsage::Storage | ERHIBufferUsage::TransferSrc
			| ERHIBufferUsage::TransferDst;
		AliveCountDesc.Memory    = ERHIMemoryUsage::GpuOnly;
		AliveCountDesc.DebugName = InDesc.DebugName;
		AliveCountBuffer         = RHI->CreateBuffer(AliveCountDesc);

		FRHIBufferDesc SortDesc{};
		SortDesc.SizeBytes = static_cast<std::uint64_t>(SortCapacity) * sizeof(std::uint32_t);
		SortDesc.Usage     = ERHIBufferUsage::Storage | ERHIBufferUsage::TransferSrc;
		SortDesc.Memory    = ERHIMemoryUsage::GpuOnly;
		SortDesc.DebugName = InDesc.DebugName;
		SortKeyBuffer      = RHI->CreateBuffer(SortDesc);
		SortedIndexBuffer  = RHI->CreateBuffer(SortDesc);

		FRHIBufferDesc DrawArgsDesc{};
		DrawArgsDesc.SizeBytes = sizeof(FGpuVfxDrawIndirectArgs);
		// `Indirect` is the whole point: this buffer is the `VkDrawIndexedIndirectCommand` argument of
		// `RecordDrawIndirect`, written by pass 3 on the device.
		DrawArgsDesc.Usage     = ERHIBufferUsage::Storage | ERHIBufferUsage::Indirect
			| ERHIBufferUsage::TransferSrc;
		DrawArgsDesc.Memory    = ERHIMemoryUsage::GpuOnly;
		DrawArgsDesc.DebugName = InDesc.DebugName;
		DrawArgsBuffer         = RHI->CreateBuffer(DrawArgsDesc);

		FRHIBufferDesc UniformDesc{};
		UniformDesc.SizeBytes = static_cast<std::uint64_t>(KVfxGpuUniformRingSlots)
			* KVfxGpuUniformSlotStride;
		UniformDesc.Usage     = ERHIBufferUsage::Uniform;
		// `CpuToGpu` is persistently mapped, so a per-frame uniform write is a memcpy + flush and is NOT
		// counted by `IRHI::GetBlockingUploadCount()` -- the observable a steady-state frame is graded on.
		UniformDesc.Memory    = ERHIMemoryUsage::CpuToGpu;
		UniformDesc.DebugName = InDesc.DebugName;
		UniformBuffer         = RHI->CreateBuffer(UniformDesc);

		if (!ParticleBuffer.IsValid() || !AliveIndexBuffer.IsValid() || !AliveCountBuffer.IsValid()
			|| !SortKeyBuffer.IsValid() || !SortedIndexBuffer.IsValid() || !DrawArgsBuffer.IsValid()
			|| !UniformBuffer.IsValid())
		{
			Release();
			return Fail("buffer creation failed");
		}

		// A one-time zero of the counter: every later clear is a device-side `FillBuffer`, so a frame
		// never performs a blocking upload just to reset a 4-byte atomic.
		const std::array<std::uint32_t, KVfxGpuAliveCountWordCount> Zeroed{};
		if (!RHI->UploadBuffer(AliveCountBuffer, std::as_bytes(std::span<const std::uint32_t>(Zeroed))))
		{
			Release();
			return Fail("the alive-count buffer could not be zero-initialized");
		}

		// Fallback textures: the descriptor for slot 0/1 must ALWAYS be legal, so a caller without an SDF
		// volume or a linear depth target still gets a dispatchable pipeline (the resolvers then report
		// "no surface" / "infinitely far", which is exactly the neutral element of each test).
		SdfTexture        = InDesc.SdfTexture.IsValid() ? InDesc.SdfTexture : CreateSdfFallback();
		SceneDepthTexture = InDesc.SceneDepthTexture.IsValid()
			? InDesc.SceneDepthTexture
			: CreateDepthFallback();
		if (!SdfTexture.IsValid() || !SceneDepthTexture.IsValid())
		{
			Release();
			return Fail("the SDF / scene-depth fallback texture could not be created");
		}

		for (std::size_t Index = 0; Index < KKernelCount; ++Index)
		{
			FRHIComputePipelineDesc PipelineDesc{};
			PipelineDesc.ComputeSpirv               = Spirv[Index];
			PipelineDesc.PushConstantBytes          = KVfxGpuSortPushConstantBytes;
			PipelineDesc.UniformBindingCount        = KVfxGpuUniformBindingCount;
			PipelineDesc.SampledTextureBindingCount = KVfxGpuSampledTextureBindingCount;
			PipelineDesc.StorageBufferBindingCount  = KVfxGpuStorageBufferBindingCount;
			PipelineDesc.StorageImageBindingCount   = 0u;
			PipelineDesc.DebugName                  = InDesc.DebugName;
			Pipelines[Index]                        = RHI->CreateComputePipeline(PipelineDesc);
			if (!Pipelines[Index].IsValid())
			{
				Release();
				return Fail("compute pipeline creation failed");
			}
		}

		return true;
	}

	/// @brief Destroys every GPU object this context owns (idempotent; safe on a never-initialized one).
	void Release()
	{
		if (RHI != nullptr)
		{
			for (FRHIComputePipelineHandle& Pipeline : Pipelines)
			{
				if (Pipeline.IsValid())
				{
					RHI->DestroyComputePipeline(Pipeline);
				}
				Pipeline = {};
			}
			if (ParticleBuffer.IsValid())
			{
				RHI->DestroyBuffer(ParticleBuffer);
			}
			if (AliveIndexBuffer.IsValid())
			{
				RHI->DestroyBuffer(AliveIndexBuffer);
			}
			if (AliveCountBuffer.IsValid())
			{
				RHI->DestroyBuffer(AliveCountBuffer);
			}
			if (SortKeyBuffer.IsValid())
			{
				RHI->DestroyBuffer(SortKeyBuffer);
			}
			if (SortedIndexBuffer.IsValid())
			{
				RHI->DestroyBuffer(SortedIndexBuffer);
			}
			if (DrawArgsBuffer.IsValid())
			{
				RHI->DestroyBuffer(DrawArgsBuffer);
			}
			if (UniformBuffer.IsValid())
			{
				RHI->DestroyBuffer(UniformBuffer);
			}
			if (bOwnsSdfTexture && SdfTexture.IsValid())
			{
				RHI->DestroyTexture(SdfTexture);
			}
			if (bOwnsDepthTexture && SceneDepthTexture.IsValid())
			{
				RHI->DestroyTexture(SceneDepthTexture);
			}
		}
		for (FRHIComputePipelineHandle& Pipeline : Pipelines)
		{
			Pipeline = {};
		}
		SdfTexture        = {};
		SceneDepthTexture = {};
		ParticleBuffer    = {};
		AliveIndexBuffer  = {};
		AliveCountBuffer  = {};
		SortKeyBuffer     = {};
		SortedIndexBuffer = {};
		DrawArgsBuffer    = {};
		UniformBuffer     = {};
		bOwnsSdfTexture   = false;
		bOwnsDepthTexture = false;
		RHI               = nullptr;
		MaxParticles      = 0u;
		SortCapacity      = 0u;
		TieBreakBits      = 0u;
		DebugName         = std::string_view{};
	}

	// ── State ────────────────────────────────────────────────────────────────────────────────

	[[nodiscard]] bool IsValid() const noexcept
	{
		if (RHI == nullptr || !ParticleBuffer.IsValid() || !AliveIndexBuffer.IsValid()
			|| !AliveCountBuffer.IsValid() || !SortKeyBuffer.IsValid()
			|| !SortedIndexBuffer.IsValid() || !DrawArgsBuffer.IsValid() || !UniformBuffer.IsValid()
			|| !SdfTexture.IsValid() || !SceneDepthTexture.IsValid())
		{
			return false;
		}
		for (const FRHIComputePipelineHandle& Pipeline : Pipelines)
		{
			if (!Pipeline.IsValid())
			{
				return false;
			}
		}
		return true;
	}

	[[nodiscard]] std::uint32_t GetMaxParticles() const noexcept { return MaxParticles; }
	/// @brief The padded, power-of-two sort array length (`>= MaxParticles`).
	[[nodiscard]] std::uint32_t GetSortCapacity() const noexcept { return SortCapacity; }
	[[nodiscard]] std::uint32_t GetSortTieBreakBits() const noexcept { return TieBreakBits; }
	/// @brief Compare-exchange dispatches a full sort costs (`136` for 65,536 keys).
	[[nodiscard]] std::uint32_t GetSortPassCount() const noexcept
	{
		return VfxGpuSortPassCount(SortCapacity);
	}
	/// @brief Workgroups of the simulate / key-gen dispatches.
	[[nodiscard]] std::uint32_t GetParticleGroupCount() const noexcept
	{
		return VfxGpuDispatchGroupCount(MaxParticles);
	}
	[[nodiscard]] std::uint32_t GetSortGroupCount() const noexcept
	{
		return VfxGpuDispatchGroupCount(SortCapacity);
	}

	[[nodiscard]] FRHIBufferHandle GetParticleBuffer() const noexcept { return ParticleBuffer; }
	[[nodiscard]] FRHIBufferHandle GetAliveIndexBuffer() const noexcept { return AliveIndexBuffer; }
	[[nodiscard]] FRHIBufferHandle GetAliveCountBuffer() const noexcept { return AliveCountBuffer; }
	[[nodiscard]] FRHIBufferHandle GetSortKeyBuffer() const noexcept { return SortKeyBuffer; }
	[[nodiscard]] FRHIBufferHandle GetSortedIndexBuffer() const noexcept { return SortedIndexBuffer; }
	[[nodiscard]] FRHIBufferHandle GetDrawArgsBuffer() const noexcept { return DrawArgsBuffer; }
	[[nodiscard]] FRHIBufferHandle GetUniformBuffer() const noexcept { return UniformBuffer; }
	[[nodiscard]] FRHITextureHandle GetSdfTexture() const noexcept { return SdfTexture; }
	[[nodiscard]] FRHITextureHandle GetSceneDepthTexture() const noexcept { return SceneDepthTexture; }
	[[nodiscard]] FRHIComputePipelineHandle GetSimulatePipeline() const noexcept
	{
		return Pipelines[KSimulateKernel];
	}
	[[nodiscard]] FRHIComputePipelineHandle GetSortKeyGenPipeline() const noexcept
	{
		return Pipelines[KSortKeyGenKernel];
	}
	[[nodiscard]] FRHIComputePipelineHandle GetBitonicSortPipeline() const noexcept
	{
		return Pipelines[KBitonicKernel];
	}
	[[nodiscard]] FRHIComputePipelineHandle GetDrawArgsPipeline() const noexcept
	{
		return Pipelines[KDrawArgsKernel];
	}

	// ── Uniform ──────────────────────────────────────────────────────────────────────────────

	/// @brief Fills in the fields the shader must never see as zero (`ParticleCapacity` / tie-break bits).
	///
	/// A caller is free to leave `ParticleCapacity == 0` and `SortTieBreakBits == 0`: the pipeline knows
	/// both, so `Record*` patches them here instead of trusting every call site to remember.
	[[nodiscard]] FGpuVfxEmitterUniform ResolveUniform(const FGpuVfxEmitterUniform& Uniform) const
		noexcept
	{
		FGpuVfxEmitterUniform Resolved = Uniform;
		if (Resolved.ParticleCapacity == 0u)
		{
			Resolved.ParticleCapacity = MaxParticles;
		}
		if (Resolved.SortTieBreakBits == 0u)
		{
			Resolved.SortTieBreakBits = TieBreakBits;
		}
		return Resolved;
	}

	/// @brief Writes the 272-byte block into one ring slot of the persistently mapped uniform buffer.
	/// @param Slot `0 .. KVfxGpuUniformRingSlots-1`; the SAME slot must be passed to the `Record*` call
	///        that consumes it. Two dispatch chains recorded into one submission MUST use two slots.
	[[nodiscard]] bool UploadUniform(const FGpuVfxEmitterUniform& Uniform, std::uint32_t Slot = 0u)
	{
		if (!IsValid() || Slot >= KVfxGpuUniformRingSlots)
		{
			return false;
		}
		const FGpuVfxEmitterUniform Resolved = ResolveUniform(Uniform);
		return RHI->UploadBuffer(UniformBuffer,
			std::as_bytes(std::span<const FGpuVfxEmitterUniform>(&Resolved, 1u)),
			static_cast<std::uint64_t>(Slot) * KVfxGpuUniformSlotStride);
	}

	// ── Recording ────────────────────────────────────────────────────────────────────────────

	/// @brief Pass 1 only: device-side counter clear + spawn / simulate / collide / compact.
	///
	/// @param bRespawnAll `true` records the RESET pass (every slot re-seeds, nothing integrates);
	///        `false` records the normal frame (integrate + compact + optional dead-slot re-spawn).
	/// @param UniformSlot The uniform ring slot `UploadUniform` wrote for THIS dispatch chain.
	[[nodiscard]] bool RecordSimulate(IRHICommandList& Commands, const FGpuVfxEmitterUniform& Uniform,
		bool bRespawnAll, std::uint32_t UniformSlot = 0u)
	{
		if (!IsValid() || UniformSlot >= KVfxGpuUniformRingSlots)
		{
			return false;
		}

		FGpuVfxEmitterUniform Resolved = ResolveUniform(Uniform);
		if (bRespawnAll)
		{
			Resolved.Flags |= KVfxEmitterFlagRespawnAll;
		}
		else
		{
			Resolved.Flags &= ~KVfxEmitterFlagRespawnAll;
		}
		if (!UploadUniform(Resolved, UniformSlot))
		{
			return false;
		}

		// Clear the atomic counter with a DEVICE command: `vkCmdFillBuffer` never leaves the GPU, so a
		// frame costs zero host round trips even though the counter is reset every frame.
		Commands.BufferBarrier(AliveCountBuffer, ERHIBufferState::StorageReadWrite,
			ERHIBufferState::TransferDst);
		Commands.FillBuffer(AliveCountBuffer, 0u, 0u, 0u);
		Commands.BufferBarrier(AliveCountBuffer, ERHIBufferState::TransferDst,
			ERHIBufferState::StorageReadWrite);
		// The particle / slot arrays are read+written by this dispatch, so they must be published from
		// whatever pass consumed them last (the sort's shader read of the previous frame).
		Commands.BufferBarrier(ParticleBuffer, ERHIBufferState::ShaderRead,
			ERHIBufferState::StorageReadWrite);
		Commands.BufferBarrier(AliveIndexBuffer, ERHIBufferState::ShaderRead,
			ERHIBufferState::StorageReadWrite);

		BindPassResources(Commands, Pipelines[KSimulateKernel], UniformSlot);
		Commands.Dispatch(GetParticleGroupCount(), 1u, 1u);
		return true;
	}

	/// @brief Pass 2: key generation + the full bitonic sort (keygen + `GetSortPassCount()` stages).
	/// @param UniformSlot The ring slot the frame's uniform lives in (the key-gen kernel reads the camera).
	[[nodiscard]] bool RecordSort(IRHICommandList& Commands, std::uint32_t UniformSlot = 0u)
	{
		if (!IsValid() || UniformSlot >= KVfxGpuUniformRingSlots)
		{
			return false;
		}

		// The key-gen dispatch reads the compacted slot list and the particle data the simulate pass
		// just wrote, so those two need a store->load dependency first.
		Commands.BufferBarrier(ParticleBuffer, ERHIBufferState::StorageReadWrite,
			ERHIBufferState::ShaderRead);
		Commands.BufferBarrier(AliveIndexBuffer, ERHIBufferState::StorageReadWrite,
			ERHIBufferState::ShaderRead);
		Commands.BufferBarrier(AliveCountBuffer, ERHIBufferState::StorageReadWrite,
			ERHIBufferState::ShaderRead);
		Commands.BufferBarrier(SortKeyBuffer, ERHIBufferState::ShaderRead,
			ERHIBufferState::StorageReadWrite);
		Commands.BufferBarrier(SortedIndexBuffer, ERHIBufferState::ShaderRead,
			ERHIBufferState::StorageReadWrite);

		FGpuVfxSortPass Pass{};
		Pass.SortCapacity = SortCapacity;
		Pass.TieBreakBits = TieBreakBits;

		BindPassResources(Commands, Pipelines[KSortKeyGenKernel], UniformSlot);
		Commands.PushComputeConstants(Pipelines[KSortKeyGenKernel], 0u, KVfxGpuSortPushConstantBytes,
			&Pass);
		Commands.Dispatch(GetSortGroupCount(), 1u, 1u);

		// `log2(N) * (log2(N) + 1) / 2` compare-exchange stages: `k` doubles every outer step and `j`
		// halves down to 1, which is the textbook bitonic network (and the reason the last stage leaves
		// the whole array ASCENDING).
		for (std::uint32_t K = 2u; K <= SortCapacity; K <<= 1u)
		{
			for (std::uint32_t J = K >> 1u; J > 0u; J >>= 1u)
			{
				Pass.K = K;
				Pass.J = J;
				// Every stage reads and writes the SAME two buffers, so consecutive stages need a real
				// compute->compute memory dependency; skipping it is the classic "the sort looks almost
				// right" bug on tile-based hardware.
				Commands.BufferBarrier(SortKeyBuffer, ERHIBufferState::StorageReadWrite,
					ERHIBufferState::StorageReadWrite);
				Commands.BufferBarrier(SortedIndexBuffer, ERHIBufferState::StorageReadWrite,
					ERHIBufferState::StorageReadWrite);
				BindPassResources(Commands, Pipelines[KBitonicKernel], UniformSlot);
				Commands.PushComputeConstants(Pipelines[KBitonicKernel], 0u,
					KVfxGpuSortPushConstantBytes, &Pass);
				Commands.Dispatch(GetSortGroupCount(), 1u, 1u);
			}
		}
		return true;
	}

	/// @brief Pass 3: write the five `VkDrawIndexedIndirectCommand` fields from the GPU alive count.
	[[nodiscard]] bool RecordDrawIndirectArgs(IRHICommandList& Commands, std::uint32_t UniformSlot = 0u)
	{
		if (!IsValid() || UniformSlot >= KVfxGpuUniformRingSlots)
		{
			return false;
		}
		Commands.BufferBarrier(AliveCountBuffer, ERHIBufferState::ShaderRead,
			ERHIBufferState::StorageReadWrite);
		Commands.BufferBarrier(DrawArgsBuffer, ERHIBufferState::ShaderRead,
			ERHIBufferState::StorageReadWrite);

		BindPassResources(Commands, Pipelines[KDrawArgsKernel], UniformSlot);
		Commands.Dispatch(1u, 1u, 1u);

		// The args buffer becomes an INDIRECT argument. `RecordDrawIndirect` is the only reader, and a
		// caller that draws through its own command list needs exactly this barrier to be legal.
		Commands.BufferBarrier(DrawArgsBuffer, ERHIBufferState::StorageReadWrite,
			ERHIBufferState::IndirectRead);
		return true;
	}

	/// @brief The whole per-frame sequence: pass 1 (normal, not reset) + pass 2 + pass 3.
	/// @param UniformSlot The ring slot this frame owns (see `KVfxGpuUniformRingSlots`).
	[[nodiscard]] bool RecordFrame(IRHICommandList& Commands, const FGpuVfxEmitterUniform& Uniform,
		std::uint32_t UniformSlot = 0u)
	{
		if (!RecordSimulate(Commands, Uniform, false, UniformSlot))
		{
			return false;
		}
		if (!RecordSort(Commands, UniformSlot))
		{
			return false;
		}
		return RecordDrawIndirectArgs(Commands, UniformSlot);
	}

	/// @brief The RESET frame: re-seeds every slot on the device (no integration, no compaction).
	[[nodiscard]] bool RecordReset(IRHICommandList& Commands, const FGpuVfxEmitterUniform& Uniform,
		std::uint32_t UniformSlot = 0u)
	{
		return RecordSimulate(Commands, Uniform, true, UniformSlot);
	}

	/// @brief `vkCmdDrawIndexedIndirect(DrawArgs, 0, 1)`: ONE draw whose instance count is GPU-written.
	///
	/// The caller owns the graphics pipeline, the vertex/index buffers and the render pass; this only
	/// records the draw itself, exactly like `FGpuSkinningContext::RecordOutputBarrier` leaves the
	/// consuming pass to its owner.
	[[nodiscard]] bool RecordDrawIndirect(IRHICommandList& Commands) const
	{
		if (!IsValid())
		{
			return false;
		}
		Commands.BufferBarrier(DrawArgsBuffer, ERHIBufferState::IndirectRead,
			ERHIBufferState::IndirectRead);
		Commands.DrawIndexedIndirect(DrawArgsBuffer, 0u, 1u, sizeof(FGpuVfxDrawIndirectArgs));
		return true;
	}

	/// @brief Transitions every observable buffer to `TransferSrc`, so a `CopyBuffer` readback is legal.
	///
	/// A production frame never calls this (nothing reads back); the acceptance suite does, once, after
	/// the frame it grades.
	[[nodiscard]] bool RecordTransferSrcBarriers(IRHICommandList& Commands) const
	{
		if (!IsValid())
		{
			return false;
		}
		Commands.BufferBarrier(ParticleBuffer, ERHIBufferState::StorageReadWrite,
			ERHIBufferState::TransferSrc);
		Commands.BufferBarrier(AliveIndexBuffer, ERHIBufferState::StorageReadWrite,
			ERHIBufferState::TransferSrc);
		Commands.BufferBarrier(AliveCountBuffer, ERHIBufferState::StorageReadWrite,
			ERHIBufferState::TransferSrc);
		Commands.BufferBarrier(SortKeyBuffer, ERHIBufferState::StorageReadWrite,
			ERHIBufferState::TransferSrc);
		Commands.BufferBarrier(SortedIndexBuffer, ERHIBufferState::StorageReadWrite,
			ERHIBufferState::TransferSrc);
		Commands.BufferBarrier(DrawArgsBuffer, ERHIBufferState::IndirectRead,
			ERHIBufferState::TransferSrc);
		return true;
	}

private:
	/// @brief Creates the 1x1x1 `+halfExtent` R8_UNorm 3D fallback (a legal `sampler3D` always).
	[[nodiscard]] FRHITextureHandle CreateSdfFallback()
	{
		FRHITextureDesc Desc{};
		Desc.Width     = 1u;
		Desc.Height    = 1u;
		Desc.Depth     = 1u;
		Desc.Format    = ERHIFormat::R8_UNorm;
		Desc.Usage     = ERHITextureUsage::Sampled | ERHITextureUsage::TransferDst;
		Desc.Dimension = ERHITextureDimension::Texture3D;
		Desc.DebugName = DebugName;
		FRHITextureHandle Texture = RHI->CreateTexture(Desc);
		if (!Texture.IsValid())
		{
			return {};
		}
		// `0xFF` decodes to `+halfExtent`, i.e. "no surface anywhere": the resolver never fires.
		const std::array<std::byte, 1> Empty{ static_cast<std::byte>(0xFF) };
		if (!RHI->UploadTexture(Texture, std::span<const std::byte>(Empty)))
		{
			RHI->DestroyTexture(Texture);
			return {};
		}
		bOwnsSdfTexture = true;
		return Texture;
	}

	/// @brief Creates the 1x1 `1e9` linear-depth fallback (depth collision never triggers).
	[[nodiscard]] FRHITextureHandle CreateDepthFallback()
	{
		FRHITextureDesc Desc{};
		Desc.Width     = 1u;
		Desc.Height    = 1u;
		Desc.Format    = ERHIFormat::R32_SFloat;
		Desc.Usage     = ERHITextureUsage::Sampled | ERHITextureUsage::TransferDst;
		Desc.DebugName = DebugName;
		FRHITextureHandle Texture = RHI->CreateTexture(Desc);
		if (!Texture.IsValid())
		{
			return {};
		}
		// `1e9` metres of linear view depth: nothing a particle can reach, so depth collision never
		// triggers against the fallback (the neutral element of the resolver).
		const float FarDepth = 1.0e9f;
		std::array<std::byte, sizeof(float)> Pixel{};
		std::memcpy(Pixel.data(), &FarDepth, sizeof(float));
		if (!RHI->UploadTexture(Texture, std::span<const std::byte>(Pixel)))
		{
			RHI->DestroyTexture(Texture);
			return {};
		}
		bOwnsDepthTexture = true;
		return Texture;
	}

	/// @brief Binds the ONE shared Set 0 shape (uniform + two textures + all six SSBOs) and a pipeline.
	///
	/// Every declared slot is bound on EVERY pass, even when the kernel does not read it: a descriptor
	/// set with a hole is an uninitialized descriptor, which the validation layer reports at dispatch
	/// time. Binding the union of the four kernels' needs once is also what lets the layouts be shared.
	/// @param UniformSlot The ring slot the uniform block is read from (offset `Slot * Stride`).
	void BindPassResources(IRHICommandList& Commands, FRHIComputePipelineHandle Pipeline,
		std::uint32_t UniformSlot)
	{
		Commands.BindComputePipeline(Pipeline);
		Commands.BindUniformBuffer(KVfxGpuEmitterUniformBinding, UniformBuffer,
			static_cast<std::uint64_t>(UniformSlot) * KVfxGpuUniformSlotStride,
			sizeof(FGpuVfxEmitterUniform));
		Commands.BindSampledTexture(KVfxGpuSdfTextureSlot, SdfTexture, ERHISamplerType::LinearClamp);
		Commands.BindSampledTexture(KVfxGpuSceneDepthSlot, SceneDepthTexture,
			ERHISamplerType::LinearClamp);
		Commands.BindStorageBuffer(KVfxGpuParticleSlot, ParticleBuffer);
		Commands.BindStorageBuffer(KVfxGpuAliveIndexSlot, AliveIndexBuffer);
		Commands.BindStorageBuffer(KVfxGpuAliveCountSlot, AliveCountBuffer);
		Commands.BindStorageBuffer(KVfxGpuSortKeySlot, SortKeyBuffer);
		Commands.BindStorageBuffer(KVfxGpuSortedIndexSlot, SortedIndexBuffer);
		Commands.BindStorageBuffer(KVfxGpuDrawArgsSlot, DrawArgsBuffer);
	}

	IRHI*      RHI            = nullptr;
	std::uint32_t MaxParticles = 0u;
	std::uint32_t SortCapacity = 0u;
	std::uint32_t TieBreakBits = 0u;

	FRHIBufferHandle ParticleBuffer{};
	FRHIBufferHandle AliveIndexBuffer{};
	FRHIBufferHandle AliveCountBuffer{};
	FRHIBufferHandle SortKeyBuffer{};
	FRHIBufferHandle SortedIndexBuffer{};
	FRHIBufferHandle DrawArgsBuffer{};
	FRHIBufferHandle UniformBuffer{};
	FRHITextureHandle SdfTexture{};
	FRHITextureHandle SceneDepthTexture{};
	bool              bOwnsSdfTexture   = false;
	bool              bOwnsDepthTexture = false;

	/// @brief `{simulate, sort key gen, bitonic, draw args}`, in `EKernelIndexType` order.
	std::array<FRHIComputePipelineHandle, KKernelCount> Pipelines{};

	std::string_view DebugName = "Maho.VfxGpuPipeline";
};

} // namespace Maho
