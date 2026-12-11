/// @file
/// @brief ACCEPTANCE SUITE for Task W2B.3 -- the Niagara-style GPU compute particle pipeline, the
///        arc-length ribbon trail, mesh-particle export and the GPU sort / indirect-args closed loop
///        (audit items M52-M54).
///
/// Contract of this header (identical to `Wave1B_GpuSkinningTests.h`, i.e. the reason it is INCLUDED and
/// not compiled on its own):
///   1. `Main.cpp` includes it AFTER the `Expect(bool, const char*)` primitive is declared, and calls
///      `RunWave2BGpuVfxTests()` once, near the end of `main()`.
///   2. The CPU blocks are pure header-only assertions: the ribbon arc-length parameterisation, the
///      mesh-particle export, the deterministic sort and the sort-key arithmetic all run with NO plugin
///      loaded where possible, and through the anonymous `VFX.dll` where the export path is the thing
///      being graded.
///   3. The GPU block installs the real `.dll`s (`Platform`, `RHI`, `Render`), creates a REAL headless
///      Vulkan device, compiles the four GLSL 450 compute kernels through `Render.dll`'s shaderc bridge
///      and runs the full 65,536-particle chain
///      Spawn -> Simulate -> Compact -> SortKey -> BitonicSort -> DrawIndirectArgs, for four different
///      physics scenes (gravity + curl noise, plane collision, SDF collision, depth collision).
///   4. No `#pragma warning` and no helper that swallows a failure.
///
/// What is graded (each numbered block below):
///   A. the cross-DLL ABI: `sizeof` / `alignof` / `offsetof` of `FGpuVfxParticle` (64 B),
///      `FGpuVfxEmitterUniform` (272 B) and `FGpuVfxDrawIndirectArgs` (20 B), the enum appends
///      (`MeshParticle` at 2, `EVfxSortModeType::None == 0`) and `FGpuVfxSortPass` == 16 B;
///   B. the arc-length ribbon UV through the REAL `IVfxService`: U is `0` at the head, `1` at the tail,
///      monotone, and every step is `distance / totalLength` -- which the spawn-ORDINAL form cannot be;
///   C. `MeshParticle` export (`FVfxMeshInstance`, `MeshId`, unit quaternion, age fraction, soft fade),
///      byte-exact determinism, and the `EVfxSortModeType` contract (far-first, deterministic, and
///      restored to pool order by a degenerate camera);
///   D. the CPU-side GPU contracts: `VfxGpuSortCapacity` / tie-break bits / pass count / group count,
///      the order-preserving float transform, the key packer, the bitonic network replayed on the CPU,
///      the shader markers and the soft-particle fade formula;
///   E. the REAL device: 65,536 particles through the whole chain, readback-verified
///      `InstanceCount == AliveCount > 0`, the particle state matching the CPU twin within 1e-4, sort
///      keys STRICTLY increasing (and the payload still in sync), the padding tail at `0xFFFFFFFF`,
///      four physics scenes, byte-identical re-runs, and 0 Vulkan Validation Error / Warning.
#pragma once

#include <Core/MahoCore.h>
#include <Math/IMath.h>
#include <Platform/IPlatform.h>
#include <RHI/IRHI.h>
#include <Render/IRender.h>
#include <VFX/IVFX.h>
#include <VFX/VfxGpuPipeline.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <limits>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace MahoSandboxWave2BVfx
{

using Maho::EVfxGpuCollisionFlagType;
using Maho::EVfxRenderType;
using Maho::EVfxSortModeType;
using Maho::FGpuVfxDrawIndirectArgs;
using Maho::FGpuVfxEmitterUniform;
using Maho::FGpuVfxParticle;
using Maho::FVfxGpuPipeline;
using Maho::FVfxGpuPipelineDesc;
using Maho::FGpuVfxSortPass;
using Maho::FVec3;
using Maho::FVec4;
using Maho::FVfxEmitterDesc;
using Maho::FVfxGpuCpuCollisionProbe;
using Maho::FVfxMeshInstance;
using Maho::FVfxRenderBatch;
using Maho::FVfxSystemDesc;

// ════════════════════════════════════════════════════════════════════════════════════════════════
// Small deterministic helpers (no `<random>`: its distributions are implementation-defined)
// ════════════════════════════════════════════════════════════════════════════════════════════════

[[nodiscard]] inline bool W2BNear(float Left, float Right, float Tolerance) noexcept
{
	return std::fabs(Left - Right) <= Tolerance;
}

[[nodiscard]] inline bool W2BFinite(const FVec3& Value) noexcept
{
	return std::isfinite(Value.X) && std::isfinite(Value.Y) && std::isfinite(Value.Z);
}

[[nodiscard]] inline float W2BDistance(const FVec3& Left, const FVec3& Right) noexcept
{
	return (Left - Right).Length();
}

// ════════════════════════════════════════════════════════════════════════════════════════════════
// A. The cross-DLL ABI of the four GPU-facing records
// ════════════════════════════════════════════════════════════════════════════════════════════════
inline void TestW2BVfxAbi()
{
	// ── A.1: the 64-byte particle record ─────────────────────────────────────────────────────
	Expect(sizeof(FGpuVfxParticle) == 64u,
		"W2B.3: FGpuVfxParticle is 64 bytes (four std430 vec4 -- the simulate SSBO's stride)");
	Expect(alignof(FGpuVfxParticle) == 16u,
		"W2B.3: FGpuVfxParticle is 16-byte aligned (vec4 members force the same in GLSL)");
	Expect(offsetof(FGpuVfxParticle, Position) == 0u && offsetof(FGpuVfxParticle, Age) == 12u
			&& offsetof(FGpuVfxParticle, Velocity) == 16u && offsetof(FGpuVfxParticle, Size) == 28u
			&& offsetof(FGpuVfxParticle, Color) == 32u && offsetof(FGpuVfxParticle, Lifetime) == 48u
			&& offsetof(FGpuVfxParticle, Rotation) == 52u && offsetof(FGpuVfxParticle, SeedUnit) == 56u
			&& offsetof(FGpuVfxParticle, Alive) == 60u,
		"W2B.3: the particle fields land on the GLSL layout 0/12/16/28/32/48/52/56/60");

	// ── A.2: the 272-byte emitter uniform block ──────────────────────────────────────────────
	Expect(sizeof(FGpuVfxEmitterUniform) == 272u && alignof(FGpuVfxEmitterUniform) == 16u,
		"W2B.3: FGpuVfxEmitterUniform is one 272-byte 16-byte-aligned std140 block");
	Expect(offsetof(FGpuVfxEmitterUniform, Timing) == 0u
			&& offsetof(FGpuVfxEmitterUniform, LifetimeSpeed) == 16u
			&& offsetof(FGpuVfxEmitterUniform, Shape) == 32u
			&& offsetof(FGpuVfxEmitterUniform, ColorStart) == 48u
			&& offsetof(FGpuVfxEmitterUniform, ColorEnd) == 64u
			&& offsetof(FGpuVfxEmitterUniform, Origin) == 80u
			&& offsetof(FGpuVfxEmitterUniform, Gravity) == 96u
			&& offsetof(FGpuVfxEmitterUniform, CameraPosition) == 112u
			&& offsetof(FGpuVfxEmitterUniform, CameraDirection) == 128u
			&& offsetof(FGpuVfxEmitterUniform, CollisionPlane) == 144u
			&& offsetof(FGpuVfxEmitterUniform, SdfBounds) == 160u
			&& offsetof(FGpuVfxEmitterUniform, ViewProj) == 176u
			&& offsetof(FGpuVfxEmitterUniform, ParticleCapacity) == 240u
			&& offsetof(FGpuVfxEmitterUniform, Seed) == 244u
			&& offsetof(FGpuVfxEmitterUniform, SortMode) == 248u
			&& offsetof(FGpuVfxEmitterUniform, SortTieBreakBits) == 252u
			&& offsetof(FGpuVfxEmitterUniform, CollisionFlags) == 256u
			&& offsetof(FGpuVfxEmitterUniform, SpawnBudget) == 260u
			&& offsetof(FGpuVfxEmitterUniform, Flags) == 264u
			&& offsetof(FGpuVfxEmitterUniform, SoftParticleDepthFadeDistance) == 268u,
		"W2B.3: the uniform block mirrors the GLSL std140 offsets exactly");
	Expect(offsetof(FGpuVfxEmitterUniform, ViewProj) % 16u == 0u,
		"W2B.3: the mat4 sits on a 16-byte boundary, which std140 requires");

	// ── A.3: the 20-byte indirect command ────────────────────────────────────────────────────
	Expect(sizeof(FGpuVfxDrawIndirectArgs) == 20u
			&& sizeof(FGpuVfxDrawIndirectArgs) == sizeof(Maho::FRHIDrawIndexedIndirectCommand),
		"W2B.3: FGpuVfxDrawIndirectArgs is bit-compatible with VkDrawIndexedIndirectCommand (20 B)");
	Expect(offsetof(FGpuVfxDrawIndirectArgs, IndexCount) == 0u
			&& offsetof(FGpuVfxDrawIndirectArgs, InstanceCount) == 4u
			&& offsetof(FGpuVfxDrawIndirectArgs, FirstIndex) == 8u
			&& offsetof(FGpuVfxDrawIndirectArgs, VertexOffset) == 12u
			&& offsetof(FGpuVfxDrawIndirectArgs, FirstInstance) == 16u,
		"W2B.3: the five indirect fields are packed 4 bytes apart, exactly like the Vulkan struct");
	Expect(Maho::KVfxGpuQuadIndexCount == 6u,
		"W2B.3: a billboard is TWO triangles, so indexCount is 6 (Niagara's quad)");

	// ── A.4: the enum appends ────────────────────────────────────────────────────────────────
	Expect(static_cast<std::uint8_t>(EVfxRenderType::SpriteBillboard) == 0u
			&& static_cast<std::uint8_t>(EVfxRenderType::Ribbon) == 1u
			&& static_cast<std::uint8_t>(EVfxRenderType::MeshParticle) == 2u
			&& static_cast<std::uint8_t>(EVfxRenderType::Count) == 3u,
		"W2B.3: MeshParticle was APPENDED at 2 (SpriteBillboard / Ribbon keep 0 / 1)");
	Expect(std::is_same_v<Maho::EVfxRendererType, EVfxRenderType>,
		"W2B.3: EVfxRendererType is an alias of EVfxRenderType, never a second enum");
	Expect(static_cast<std::uint8_t>(EVfxSortModeType::None) == 0u
			&& static_cast<std::uint8_t>(EVfxSortModeType::ViewDepth) == 1u
			&& static_cast<std::uint8_t>(EVfxSortModeType::ViewDistance) == 2u,
		"W2B.3: EVfxSortModeType is None / ViewDepth / ViewDistance with None == 0");
	Expect(sizeof(FVfxMeshInstance) == 64u && sizeof(FVfxMeshInstance) == sizeof(FGpuVfxParticle),
		"W2B.3: a mesh instance is 64 B -- the same size as a GPU particle (the one-memcpy bridge)");

	// ── A.5: validation of the appended emitter fields ───────────────────────────────────────
	{
		FVfxEmitterDesc Emitter;
		Expect(Emitter.IsValid(), "W2B.3: a default emitter is still valid after the appends");
		Expect(Emitter.SoftParticleDepthFadeDistance == 0.0f
				&& Emitter.SortMode == EVfxSortModeType::None && Emitter.MeshScale == 1.0f,
			"W2B.3: the new fields default to the pre-Wave-2B behaviour (no fade / no sort / x1)");

		FVfxEmitterDesc BadFade = Emitter;
		BadFade.SoftParticleDepthFadeDistance = -1.0f;
		Expect(!BadFade.IsValid(), "W2B.3: a negative soft-particle fade is rejected");

		FVfxEmitterDesc BadScale = Emitter;
		BadScale.MeshScale = 0.0f;
		Expect(!BadScale.IsValid(), "W2B.3: a zero mesh scale is rejected (a mesh would vanish)");

		FVfxEmitterDesc BadSort = Emitter;
		BadSort.SortMode = static_cast<EVfxSortModeType>(9);
		Expect(!BadSort.IsValid(), "W2B.3: an out-of-range SortMode cast is rejected at registration");

		FVfxEmitterDesc BadRender = Emitter;
		BadRender.RenderType = static_cast<EVfxRenderType>(9);
		Expect(!BadRender.IsValid(), "W2B.3: an out-of-range RenderType cast is rejected too");
	}

	// ── A.6: the sort push constant and the Set 0 slot map ───────────────────────────────────
	Expect(sizeof(FGpuVfxSortPass) == 16u && sizeof(FGpuVfxSortPass) == Maho::KVfxGpuSortPushConstantBytes,
		"W2B.3: the bitonic stage descriptor is one 16-byte push constant");
	Expect(Maho::KVfxGpuStorageBufferBindingCount == 6u
			&& Maho::KStorageBufferBindingBase == 12u
			&& Maho::KStorageBufferBindingBase + Maho::KVfxGpuStorageBufferBindingCount == 18u,
		"W2B.3: the six SSBOs occupy Set 0 bindings 12..17, inside the 12..19 storage group");
	Expect(Maho::KVfxGpuStorageBufferBindingCount <= Maho::KMaxStorageBufferBindings
			&& Maho::KStorageImageBindingBase == 20u && Maho::KMaxStorageImageBindings == 4u,
		"W2B.3: the SSBO band ends before the storage-image group (strictly 20..23)");
	Expect(Maho::KMaxUniformBindings == 4u && Maho::KMaxSampledTextureBindings == 8u,
		"W2B.3: uniform 0..3 / sampled 4..11 / storage 12..19 / images 20..23 (the Wave 0 table)");
	Expect(Maho::KVfxGpuSdfTextureSlot == 0u && Maho::KVfxGpuSceneDepthSlot == 1u
			&& Maho::KMaxUniformBindings + Maho::KVfxGpuSceneDepthSlot == 5u,
		"W2B.3: the SDF / scene-depth samplers sit on Set 0 bindings 4 and 5");
	Expect(Maho::KVfxGpuThreadGroupSize == 64u && Maho::KVfxGpuMaxParticles == 1048576u,
		"W2B.3: the kernels are 64-wide and the capacity ceiling is 1,048,576 particles");
}

// ════════════════════════════════════════════════════════════════════════════════════════════════
// B. The arc-length ribbon UV, graded through the REAL `IVfxService`
// ════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief Registers + spawns one emitter and ticks it, returning the exported batch's ribbon data.
struct FW2BRibbonFixture
{
	std::vector<Maho::FVfxRibbonVertex> Vertices;
	std::uint32_t                      LiveParticles = 0;
};

[[nodiscard]] inline FW2BRibbonFixture W2BRunRibbonFixture(Maho::IVfxService& Vfx,
	const FVfxEmitterDesc& Emitter, std::uint32_t Seed, int Ticks, float Dt)
{
	FW2BRibbonFixture Fixture;
	Vfx.Clear();

	FVfxSystemDesc System;
	System.SystemId = 1u;
	System.Emitters = std::span<const FVfxEmitterDesc>(&Emitter, 1u);
	if (!Vfx.RegisterSystem(System))
	{
		return Fixture;
	}

	Maho::FVfxInstanceHandle Handle;
	if (!Vfx.SpawnSystem(1u, FVec3{ 0.0f, 0.0f, 0.0f }, Seed, Handle))
	{
		return Fixture;
	}
	for (int Step = 0; Step < Ticks; ++Step)
	{
		Vfx.Tick(Dt, nullptr, nullptr);
	}

	FVfxRenderBatch Batch;
	Vfx.BuildRenderBatch(Batch);
	Fixture.LiveParticles = Batch.NumLiveParticles;
	Fixture.Vertices.assign(Batch.RibbonVertices.begin(),
		Batch.RibbonVertices.begin() + static_cast<std::ptrdiff_t>(Batch.NumRibbonVertices));
	return Fixture;
}

inline void TestW2BVfxRibbonArcLength()
{
	Maho::FModuleManager Modules;
	Modules.SetShadowCopyEnabled(true);
	const std::array<std::string_view, 1> Batch{ "VFX" };
	const bool bInstalled = Modules.InstallBatch(Batch);
	Maho::IVfxService* Vfx = Maho::GetVfxService();
	Expect(bInstalled && Vfx != nullptr,
		"W2B.3: VFX.dll installed anonymously for the ribbon arc-length gate");
	if (Vfx == nullptr)
	{
		Modules.UninstallAll();
		return;
	}

	// A trail whose samples are DELIBERATELY unevenly spaced: the speeds span a 1:9 range and the cone
	// is wide, so consecutive samples sit at wildly different distances. The spawn-ORDINAL
	// parameterisation this task replaces would give every step the same `1 / (N - 1)`, which is exactly
	// the stretching the plan asks to remove.
	FVfxEmitterDesc Emitter;
	Emitter.EmitterId           = 1u;
	Emitter.RenderType          = EVfxRenderType::Ribbon;
	Emitter.MaxParticles        = 32u;
	Emitter.BurstCount          = 16u;
	Emitter.SpawnRatePerSec     = 0.0f;
	Emitter.LifetimeMin         = 5.0f;
	Emitter.LifetimeMax         = 5.0f;
	Emitter.InitialSpeedMin     = 1.0f;
	Emitter.InitialSpeedMax     = 9.0f;
	Emitter.ConeHalfAngleRad    = 1.1f;
	Emitter.Gravity             = FVec3{ 0.0f, 0.0f, 0.0f };
	Emitter.Drag                = 0.0f;
	Emitter.SizeStart           = 0.2f;
	Emitter.SizeEnd             = 0.2f;

	const FW2BRibbonFixture Fixture = W2BRunRibbonFixture(*Vfx, Emitter, 0xA5A5u, 5, 0.02f);
	Expect(Fixture.LiveParticles >= 4u
			&& Fixture.Vertices.size() == static_cast<std::size_t>(Fixture.LiveParticles) * 2u,
		"W2B.3: a ribbon emitter still exports exactly two vertices per live particle");
	if (Fixture.Vertices.size() < 8u)
	{
		Modules.UninstallAll();
		return;
	}

	const std::uint32_t TrailCount = Fixture.LiveParticles;

	// B.1 -- U starts at EXACTLY 0 and ends at EXACTLY 1 (cumulative / total, both exact).
	Expect(Fixture.Vertices[0].U == 0.0f && Fixture.Vertices[1].U == 0.0f,
		"W2B.3: the trail head reports U == 0 exactly");
	Expect(Fixture.Vertices[Fixture.Vertices.size() - 1u].U == 1.0f,
		"W2B.3: the trail tail reports U == 1 exactly (cumulative == total, so the division is exact)");

	// B.2 -- the vertex PAIR of one sample shares one U, and U is monotone along the trail.
	bool bPairShared   = true;
	bool bMonotone     = true;
	bool bInRange      = true;
	float PreviousU    = 0.0f;
	for (std::uint32_t Sample = 0; Sample < TrailCount; ++Sample)
	{
		const float U0 = Fixture.Vertices[Sample * 2u].U;
		const float U1 = Fixture.Vertices[Sample * 2u + 1u].U;
		bPairShared = bPairShared && (U0 == U1);
		bInRange    = bInRange && (U0 >= 0.0f) && (U1 <= 1.0f);
		if (Sample > 0u)
		{
			bMonotone = bMonotone && (U0 >= PreviousU);
		}
		PreviousU = U0;
	}
	Expect(bPairShared, "W2B.3: both vertices of one ribbon sample carry the same U (a strip, not a fan)");
	Expect(bInRange, "W2B.3: every U stays inside [0, 1]");
	Expect(bMonotone, "W2B.3: U is monotone non-decreasing from head to tail");

	// B.3 -- TRUE ARC LENGTH: every step is `distance / totalLength`.
	//        The sample centre is the midpoint of the exported pair (the consumer's own reconstruction).
	std::vector<FVec3> Centres(TrailCount);
	for (std::uint32_t Sample = 0; Sample < TrailCount; ++Sample)
	{
		Centres[Sample] = (Fixture.Vertices[Sample * 2u].Position
			+ Fixture.Vertices[Sample * 2u + 1u].Position) * 0.5f;
	}

	float TotalLength = 0.0f;
	std::vector<float> SegmentLength(TrailCount - 1u);
	for (std::uint32_t Sample = 0; Sample + 1u < TrailCount; ++Sample)
	{
		SegmentLength[Sample] = W2BDistance(Centres[Sample], Centres[Sample + 1u]);
		TotalLength += SegmentLength[Sample];
	}
	Expect(TotalLength > 0.1f, "W2B.3: the fixture trail really has a non-trivial length");

	float WorstStepError = 0.0f;
	for (std::uint32_t Sample = 0; Sample + 1u < TrailCount; ++Sample)
	{
		const float MeasuredStep = Fixture.Vertices[(Sample + 1u) * 2u].U
			- Fixture.Vertices[Sample * 2u].U;
		const float ExpectedStep = SegmentLength[Sample] / TotalLength;
		WorstStepError = (std::max)(WorstStepError, std::fabs(MeasuredStep - ExpectedStep));
	}
	Expect(WorstStepError < 2.0e-4f,
		"W2B.3: HARD: every U step equals its segment's share of the arc length (within 2e-4)");

	// B.4 -- the NEGATIVE control that makes B.3 meaningful: the ordinal form would give every step the
	//        same 1/(N-1), and at least one real step must differ from it by a wide margin.
	const float OrdinalStep = 1.0f / static_cast<float>(TrailCount - 1u);
	float WorstOrdinalDelta = 0.0f;
	for (std::uint32_t Sample = 0; Sample < TrailCount - 1u; ++Sample)
	{
		const float MeasuredStep = Fixture.Vertices[(Sample + 1u) * 2u].U
			- Fixture.Vertices[Sample * 2u].U;
		WorstOrdinalDelta = (std::max)(WorstOrdinalDelta, std::fabs(MeasuredStep - OrdinalStep));
	}
	Expect(WorstOrdinalDelta > OrdinalStep * 0.25f,
		"W2B.3: the trail is genuinely non-uniform (the old ordinal U would be visibly wrong here)");

	// B.5 -- a zero-length trail (every sample coincident) degrades to the evenly spaced form, which is
	//        the only answer that still lands inside [0, 1].
	{
		FVfxEmitterDesc Still = Emitter;
		Still.InitialSpeedMin = 0.0f;
		Still.InitialSpeedMax = 0.0f;
		Still.ConeHalfAngleRad = 0.0f;
		const FW2BRibbonFixture Degenerate = W2BRunRibbonFixture(*Vfx, Still, 0xBEEFu, 5, 0.02f);
		bool  bDegenerateOk = Degenerate.Vertices.size() >= 4u;
		float Previous      = 0.0f;
		for (std::size_t Index = 0; Index < Degenerate.Vertices.size(); ++Index)
		{
			const float U = Degenerate.Vertices[Index].U;
			bDegenerateOk = bDegenerateOk && std::isfinite(U) && U >= 0.0f && U <= 1.0f
				&& U >= Previous - 1.0e-6f;
			Previous = U;
		}
		Expect(bDegenerateOk,
			"W2B.3: a zero-length trail still exports finite, monotone U inside [0, 1]");
	}

	// B.6 -- a ribbon is NOT sorted by the view: its samples must stay in trail order, or the strip
	//        would fold on itself. That is the documented asymmetry against sprites / meshes.
	{
		// Re-run the primary fixture: B.5 replaced the live system with the degenerate one, and this
		// block grades the ORIGINAL (non-uniform) trail.
		const FW2BRibbonFixture Again = W2BRunRibbonFixture(*Vfx, Emitter, 0xA5A5u, 5, 0.02f);
		Expect(Again.Vertices.size() == Fixture.Vertices.size(),
			"W2B.3: the primary ribbon fixture reproduced its sample count");

		Vfx->SetSortView(FVec3{ 0.0f, 0.0f, -50.0f }, FVec3{ 0.0f, 0.0f, 1.0f });
		FVfxRenderBatch Sorted;
		Vfx->BuildRenderBatch(Sorted);
		bool bTrailOrderKept = Sorted.NumRibbonVertices == Again.Vertices.size()
			&& Sorted.NumRibbonVertices > 0u;
		for (std::uint32_t Sample = 0; bTrailOrderKept && Sample < TrailCount; ++Sample)
		{
			bTrailOrderKept = Sorted.RibbonVertices[Sample * 2u].U == Again.Vertices[Sample * 2u].U;
		}
		Expect(bTrailOrderKept,
			"W2B.3: a view sort leaves the ribbon strip's sample order untouched (no self-folding)");
		Vfx->SetSortView(FVec3{}, FVec3{});
	}

	Expect(Vfx->GetLiveParticleCount() == Fixture.LiveParticles,
		"W2B.3: the service's live counter agrees with the exported ribbon vertex count");

	Modules.UninstallAll();
	Expect(Maho::GetVfxService() == nullptr, "W2B.3: VFX.dll uninstalled cleanly after the ribbon gate");
}

// ════════════════════════════════════════════════════════════════════════════════════════════════
// C. Mesh-particle export + deterministic view sorting (through the REAL `IVfxService`)
// ════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief Runs one sprite emitter and returns its exported instances (the raw view-sort fixture).
[[nodiscard]] inline std::vector<Maho::FVfxSpriteInstance> W2BRunSpriteFixture(Maho::IVfxService& Vfx,
	const FVfxEmitterDesc& Emitter, std::uint32_t Seed, int Ticks, float Dt, bool bInstallSortView,
	const FVec3& CameraPosition, const FVec3& CameraDirection)
{
	Vfx.Clear();
	FVfxSystemDesc System;
	System.SystemId = 7u;
	System.Emitters = std::span<const FVfxEmitterDesc>(&Emitter, 1u);
	if (!Vfx.RegisterSystem(System))
	{
		return {};
	}
	Maho::FVfxInstanceHandle Handle;
	if (!Vfx.SpawnSystem(7u, FVec3{ 0.0f, 0.0f, 0.0f }, Seed, Handle))
	{
		return {};
	}
	if (bInstallSortView)
	{
		Vfx.SetSortView(CameraPosition, CameraDirection);
	}
	for (int Step = 0; Step < Ticks; ++Step)
	{
		Vfx.Tick(Dt, nullptr, nullptr);
	}

	FVfxRenderBatch Batch;
	Vfx.BuildRenderBatch(Batch);
	return std::vector<Maho::FVfxSpriteInstance>(Batch.Sprites.begin(),
		Batch.Sprites.begin() + static_cast<std::ptrdiff_t>(Batch.NumSprites));
}

inline void TestW2BVfxMeshParticlesAndSort()
{
	Maho::FModuleManager Modules;
	Modules.SetShadowCopyEnabled(true);
	const std::array<std::string_view, 1> Batch{ "VFX" };
	const bool bInstalled = Modules.InstallBatch(Batch);
	Maho::IVfxService* Vfx = Maho::GetVfxService();
	Expect(bInstalled && Vfx != nullptr,
		"W2B.3: VFX.dll installed anonymously for the mesh-particle + sort gate");
	if (Vfx == nullptr)
	{
		Modules.UninstallAll();
		return;
	}

	// ── C.1: MeshParticle export ─────────────────────────────────────────────────────────────
	FVfxEmitterDesc Mesh;
	Mesh.EmitterId                          = 2u;
	Mesh.RenderType                         = EVfxRenderType::MeshParticle;
	Mesh.MaxParticles                       = 48u;
	Mesh.BurstCount                         = 12u;
	Mesh.SpawnRatePerSec                    = 0.0f;
	Mesh.LifetimeMin                        = 4.0f;
	Mesh.LifetimeMax                        = 4.0f;
	Mesh.InitialSpeedMin                    = 1.0f;
	Mesh.InitialSpeedMax                    = 3.0f;
	Mesh.ConeHalfAngleRad                   = 0.6f;
	Mesh.Gravity                            = FVec3{ 0.0f, -9.81f, 0.0f };
	Mesh.SizeStart                          = 0.5f;
	Mesh.SizeEnd                            = 0.1f;
	Mesh.MeshId                             = 4711u;
	Mesh.MeshScale                          = 2.0f;
	Mesh.SoftParticleDepthFadeDistance      = 0.75f;

	const auto RunMesh = [Vfx, &Mesh]() -> std::vector<FVfxMeshInstance>
	{
		Vfx->Clear();
		FVfxSystemDesc System;
		System.SystemId = 2u;
		System.Emitters = std::span<const FVfxEmitterDesc>(&Mesh, 1u);
		if (!Vfx->RegisterSystem(System))
		{
			return {};
		}
		Maho::FVfxInstanceHandle Handle;
		if (!Vfx->SpawnSystem(2u, FVec3{ 0.0f, 1.0f, 0.0f }, 0xC0FFEEu, Handle))
		{
			return {};
		}
		for (int Step = 0; Step < 8; ++Step)
		{
			Vfx->Tick(0.02f, nullptr, nullptr);
		}
		FVfxRenderBatch Result;
		Vfx->BuildRenderBatch(Result);
		return std::vector<FVfxMeshInstance>(Result.MeshInstances.begin(),
			Result.MeshInstances.begin() + static_cast<std::ptrdiff_t>(Result.NumMeshInstances));
	};

	const std::vector<FVfxMeshInstance> MeshRun = RunMesh();
	Expect(!MeshRun.empty(), "W2B.3: a MeshParticle emitter exported at least one instance");

	bool  bIdentityKept = true;
	bool  bUnitRotation = true;
	bool  bAgeInRange   = true;
	bool  bFinite       = true;
	for (const FVfxMeshInstance& Instance : MeshRun)
	{
		bIdentityKept = bIdentityKept && Instance.MeshId == 4711u
			&& Instance.SoftParticleDepthFadeDistance == 0.75f && Instance.Scale > 0.0f;
		const float RotationLength = std::sqrt(Instance.Rotation.X * Instance.Rotation.X
			+ Instance.Rotation.Y * Instance.Rotation.Y
			+ Instance.Rotation.Z * Instance.Rotation.Z
			+ Instance.Rotation.W * Instance.Rotation.W);
		bUnitRotation = bUnitRotation && W2BNear(RotationLength, 1.0f, 1.0e-5f);
		bAgeInRange   = bAgeInRange && Instance.AgeFraction >= 0.0f && Instance.AgeFraction <= 1.0f;
		bFinite       = bFinite && W2BFinite(Instance.Position) && std::isfinite(Instance.Scale);
	}
	Expect(bIdentityKept,
		"W2B.3: every instance carries the emitter's MeshId, MeshScale product and soft-fade distance");
	Expect(bUnitRotation,
		"W2B.3: the instance rotation is a UNIT quaternion (a renderer can use it without renormalising)");
	Expect(bAgeInRange, "W2B.3: the exported AgeFraction is normalised into [0, 1]");
	Expect(bFinite, "W2B.3: every exported mesh instance is finite");

	// ── C.2: byte-exact determinism of the whole export ─────────────────────────────────────
	{
		const std::vector<FVfxMeshInstance> Again = RunMesh();
		Expect(Again.size() == MeshRun.size()
				&& std::memcmp(Again.data(), MeshRun.data(),
					   MeshRun.size() * sizeof(FVfxMeshInstance)) == 0,
			"W2B.3: two identical runs export BYTE-identical mesh instances (memcmp == 0)");
	}

	// ── C.3: a sprite emitter is NOT exported as mesh instances, and vice versa ─────────────
	{
		FVfxEmitterDesc Sprites = Mesh;
		Sprites.RenderType      = EVfxRenderType::SpriteBillboard;
		Vfx->Clear();
		FVfxSystemDesc System;
		System.SystemId = 3u;
		System.Emitters = std::span<const FVfxEmitterDesc>(&Sprites, 1u);
		Expect(Vfx->RegisterSystem(System), "W2B.3: the sprite sibling system registered");
		Maho::FVfxInstanceHandle Handle;
		Expect(Vfx->SpawnSystem(3u, FVec3{}, 1u, Handle), "W2B.3: the sprite sibling spawned");
		for (int Step = 0; Step < 4; ++Step)
		{
			Vfx->Tick(0.02f, nullptr, nullptr);
		}
		FVfxRenderBatch Mixed;
		Vfx->BuildRenderBatch(Mixed);
		Expect(Mixed.NumMeshInstances == 0u && Mixed.NumSprites > 0u,
			"W2B.3: a sprite emitter exports sprites and NO mesh instances");
	}

	// ── C.4: EVfxSortModeType::ViewDistance -- far first, deterministic ─────────────────────
	FVfxEmitterDesc Sorted = Mesh;
	Sorted.RenderType          = EVfxRenderType::SpriteBillboard;
	Sorted.SortMode            = EVfxSortModeType::ViewDistance;
	Sorted.BurstCount          = 24u;
	Sorted.ConeHalfAngleRad    = 1.2f;
	Sorted.InitialSpeedMin     = 1.0f;
	Sorted.InitialSpeedMax     = 8.0f;

	const FVec3 CameraPosition{ 0.0f, 0.0f, -30.0f };
	const FVec3 CameraDirection{ 0.0f, 0.0f, 1.0f };

	const std::vector<Maho::FVfxSpriteInstance> SortedRun = W2BRunSpriteFixture(*Vfx, Sorted,
		0x5EEDu, 8, 0.02f, true, CameraPosition, CameraDirection);
	Expect(SortedRun.size() >= 4u, "W2B.3: the sorted sprite fixture produced live sprites");

	bool  bFarFirst = true;
	float PreviousDistance = std::numeric_limits<float>::max();
	for (const Maho::FVfxSpriteInstance& Sprite : SortedRun)
	{
		const float Distance = W2BDistance(Sprite.Position, CameraPosition);
		bFarFirst = bFarFirst && Distance <= PreviousDistance + 1.0e-4f;
		PreviousDistance = Distance;
	}
	Expect(bFarFirst, "W2B.3: HARD: ViewDistance exports the FARTHEST sprite first (blend order)");
	Expect(std::fabs(W2BDistance(SortedRun.front().Position, CameraPosition)
			- W2BDistance(SortedRun.back().Position, CameraPosition)) > 0.1f,
		"W2B.3: the sort really reordered the batch (front and back are different distances)");

	// Determinism: the same camera + seed reproduces the same order, byte for byte.
	{
		const std::vector<Maho::FVfxSpriteInstance> Again = W2BRunSpriteFixture(*Vfx, Sorted,
			0x5EEDu, 8, 0.02f, true, CameraPosition, CameraDirection);
		Expect(Again.size() == SortedRun.size()
				&& std::memcmp(Again.data(), SortedRun.data(),
					   SortedRun.size() * sizeof(Maho::FVfxSpriteInstance)) == 0,
			"W2B.3: the sorted export is BYTE-identical for the same seed and camera");
	}

	// ── C.5: None keeps the pool order, and a degenerate camera disables the sort again ────
	{
		FVfxEmitterDesc PoolOrder = Sorted;
		PoolOrder.SortMode        = EVfxSortModeType::None;
		const std::vector<Maho::FVfxSpriteInstance> NoneRun = W2BRunSpriteFixture(*Vfx, PoolOrder,
			0x5EEDu, 8, 0.02f, true, CameraPosition, CameraDirection);
		Expect(NoneRun.size() == SortedRun.size(),
			"W2B.3: the None-mode run exported the same number of sprites");
		Expect(!NoneRun.empty()
				&& std::memcmp(NoneRun.data(), SortedRun.data(),
					   NoneRun.size() * sizeof(Maho::FVfxSpriteInstance)) != 0,
			"W2B.3: ... but in POOL order (the sort really depends on SortMode)");

		// Re-installing a zero-length direction must fall back to exactly the pool order.
		const std::vector<Maho::FVfxSpriteInstance> DegenerateView = W2BRunSpriteFixture(*Vfx, Sorted,
			0x5EEDu, 8, 0.02f, true, CameraPosition, FVec3{});
		Expect(DegenerateView.size() == NoneRun.size()
				&& std::memcmp(DegenerateView.data(), NoneRun.data(),
					   NoneRun.size() * sizeof(Maho::FVfxSpriteInstance)) == 0,
			"W2B.3: a zero-length camera direction disables sorting (identical to SortMode None)");
	}

	Vfx->Clear();
	Modules.UninstallAll();
	Expect(Maho::GetVfxService() == nullptr, "W2B.3: VFX.dll uninstalled cleanly after the mesh gate");
}

// ════════════════════════════════════════════════════════════════════════════════════════════════
// D. The CPU-side GPU contracts: sort arithmetic, the bitonic network, the shader markers
// ════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief Replays the GPU's bitonic network on the CPU (the exact `k`/`j` loop of `RecordSort`).
///
/// This is the oracle for "the network is a sort": if the `(i & k)` direction or the `i ^ j` pairing
/// were wrong, the array would come out merely nearly-sorted, which is the failure mode a GPU test that
/// only checks "some keys increased" would miss.
inline void W2BCpuBitonicSort(std::vector<std::uint32_t>& Keys, std::vector<std::uint32_t>& Payload,
	std::uint32_t SortCapacity)
{
	for (std::uint32_t K = 2u; K <= SortCapacity; K <<= 1u)
	{
		for (std::uint32_t J = K >> 1u; J > 0u; J >>= 1u)
		{
			for (std::uint32_t Index = 0; Index < SortCapacity; ++Index)
			{
				const std::uint32_t Partner = Index ^ J;
				if (Partner <= Index)
				{
					continue;
				}
				const bool bAscending = ((Index & K) == 0u);
				const bool bSwap = bAscending ? (Keys[Index] > Keys[Partner])
											  : (Keys[Index] < Keys[Partner]);
				if (bSwap)
				{
					std::swap(Keys[Index], Keys[Partner]);
					std::swap(Payload[Index], Payload[Partner]);
				}
			}
		}
	}
}

/// @brief The three-line soft-particle fade, transcribed from `KVfxSoftParticleFragmentGlsl`.
[[nodiscard]] inline float W2BSoftFadeCpu(float SceneDepthLinear, float ParticleDepthLinear,
	float FadeDistance) noexcept
{
	if (!(FadeDistance > 0.0f))
	{
		return 1.0f;
	}
	return std::clamp((SceneDepthLinear - ParticleDepthLinear) / FadeDistance, 0.0f, 1.0f);
}

inline void TestW2BVfxSortAndSoftParticlesCpu()
{
	// ── D.1: capacity / tie-break / pass-count arithmetic ────────────────────────────────────
	Expect(Maho::VfxGpuSortCapacity(1u) == 1u && Maho::VfxGpuSortCapacity(2u) == 2u
			&& Maho::VfxGpuSortCapacity(1000u) == 1024u
			&& Maho::VfxGpuSortCapacity(65536u) == 65536u
			&& Maho::VfxGpuSortCapacity(65537u) == 131072u,
		"W2B.3: the sort capacity is the next power of two (a bitonic array must be one)");
	Expect(Maho::VfxGpuSortTieBreakBits(65536u) == 16u
			&& Maho::VfxGpuSortTieBreakBits(131072u) == 17u
			&& Maho::VfxGpuSortTieBreakBits(1024u) == 10u,
		"W2B.3: TieBreakBits is log2(SortCapacity), which is how many index bits the key keeps");
	Expect(Maho::VfxGpuSortPassCount(65536u) == 136u && Maho::VfxGpuSortPassCount(1024u) == 55u
			&& Maho::VfxGpuSortPassCount(1u) == 0u && Maho::VfxGpuSortPassCount(2u) == 1u,
		"W2B.3: a bitonic sort costs log2(N)*(log2(N)+1)/2 dispatches (136 for 65,536)");
	Expect(Maho::VfxGpuDispatchGroupCount(65536u) == 1024u
			&& Maho::VfxGpuDispatchGroupCount(65537u) == 1025u
			&& Maho::VfxGpuDispatchGroupCount(1u) == 1u
			&& Maho::VfxGpuDispatchGroupCount(0u) == 0u,
		"W2B.3: the group count is ceil(N / 64) (and zero threads dispatch nothing)");
	Expect(Maho::VfxGpuDispatchGroupCount(128u, 32u) == 4u,
		"W2B.3: the group count honours a non-default workgroup width");

	// ── D.2: the order-preserving float transform ─────────────────────────────────────────────
	{
		const std::array<float, 7> Sorted = {
			-1.0e9f, -10.0f, -0.5f, 0.0f, 0.5f, 10.0f, 1.0e9f };
		bool bMonotone = true;
		for (std::size_t Index = 0; Index + 1u < Sorted.size(); ++Index)
		{
			bMonotone = bMonotone
				&& Maho::VfxGpuOrderFloat(Sorted[Index]) < Maho::VfxGpuOrderFloat(Sorted[Index + 1u]);
		}
		Expect(bMonotone,
			"W2B.3: VfxGpuOrderFloat is strictly monotone across zero and the negatives");
		Expect(Maho::VfxGpuOrderFloat(0.0f) == 0x80000000u
				&& Maho::VfxGpuOrderFloat(-0.0f) == 0x7FFFFFFFu,
			"W2B.3: the transform is the standard total-order mapping (+0 -> 0x80000000)");
	}

	// ── D.3: the 32-bit key packer ───────────────────────────────────────────────────────────
	{
		const std::uint32_t Bits = 16u;
		const std::uint32_t Mask = (1u << Bits) - 1u;

		// FAR first: a larger distance must produce a SMALLER key.
		const std::uint32_t NearKey = Maho::VfxGpuBuildSortKey(1.0f, 7u, Bits);
		const std::uint32_t FarKey  = Maho::VfxGpuBuildSortKey(100.0f, 7u, Bits);
		Expect(FarKey < NearKey,
			"W2B.3: a FARTHER particle gets a SMALLER key (the blend order is far-to-near)");

		// The payload index survives in the low bits, which is what breaks a depth tie.
		Expect((NearKey & Mask) == 7u && (FarKey & Mask) == 7u,
			"W2B.3: the particle index is packed into the low TieBreakBits bits");
		const std::uint32_t TieA = Maho::VfxGpuBuildSortKey(5.0f, 100u, Bits);
		const std::uint32_t TieB = Maho::VfxGpuBuildSortKey(5.0f, 200u, Bits);
		Expect(TieA < TieB && (TieA >> Bits) == (TieB >> Bits),
			"W2B.3: two particles in the same depth bucket are ordered by their index");

		// Uniqueness over a whole capacity, which is what makes the sorted key sequence STRICT.
		std::vector<std::uint32_t> Keys(65536u);
		for (std::uint32_t Index = 0; Index < 65536u; ++Index)
		{
			Keys[Index] = Maho::VfxGpuBuildSortKey(0.0f, Index, Bits);
		}
		std::sort(Keys.begin(), Keys.end());
		const auto UniqueEnd = std::unique(Keys.begin(), Keys.end());
		Expect(static_cast<std::uint32_t>(UniqueEnd - Keys.begin()) == 65536u,
			"W2B.3: 65,536 particles produce 65,536 DISTINCT keys (no depth tie can survive)");

		// A padding key must sort after every live key: one bucket below all-ones.
		const std::uint32_t AllOnesKey = Maho::VfxGpuBuildSortKey(-1.0e30f, 0xFFFFu, Bits);
		Expect(AllOnesKey < Maho::KVfxGpuPaddingSortKey,
			"W2B.3: the worst-case live key stays below the 0xFFFFFFFF padding key");
	}

	// ── D.4: the bitonic network really sorts (replayed on the CPU with the GPU's k/j loop) ──
	{
		const std::uint32_t SortCapacity = 1024u;
		std::vector<std::uint32_t> Keys(SortCapacity);
		std::vector<std::uint32_t> Payload(SortCapacity);
		std::uint32_t State = 0x12345678u;
		for (std::uint32_t Index = 0; Index < SortCapacity; ++Index)
		{
			State             = (State * 1664525u) + 1013904223u;
			Keys[Index]       = State;
			Payload[Index]    = Index;
		}
		const std::vector<std::uint32_t> Original = Keys;

		W2BCpuBitonicSort(Keys, Payload, SortCapacity);

		bool bAscending = true;
		for (std::uint32_t Index = 0; Index + 1u < SortCapacity; ++Index)
		{
			bAscending = bAscending && Keys[Index] <= Keys[Index + 1u];
		}

		// The key OUTPUT must be exactly the input multiset, and the payload must be the permutation that
		// produced it -- a compare-exchange that swaps the keys but not the payload is the classic bug
		// this assertion exists for, and it is invisible in a "the keys look sorted" check alone.
		std::vector<std::uint32_t> SortedOriginal = Original;
		std::sort(SortedOriginal.begin(), SortedOriginal.end());
		const bool bSameMultiset = Keys == SortedOriginal;

		std::vector<std::uint8_t> Seen(SortCapacity, 0u);
		bool bPermutation = true;
		for (std::uint32_t Index = 0; Index < SortCapacity; ++Index)
		{
			bPermutation = bPermutation && Payload[Index] < SortCapacity
				&& Seen[Payload[Index]] == 0u;
			if (Payload[Index] < SortCapacity)
			{
				Seen[Payload[Index]] = 1u;
			}
		}
		bool bPayloadMatchesKeys = true;
		for (std::uint32_t Index = 0; Index < SortCapacity; ++Index)
		{
			bPayloadMatchesKeys = bPayloadMatchesKeys && Keys[Index] == Original[Payload[Index]];
		}

		Expect(bAscending, "W2B.3: the (i & k)/(i ^ j) bitonic network sorts an arbitrary key array");
		Expect(bSameMultiset, "W2B.3: the network is a permutation of the input keys (nothing lost)");
		Expect(bPermutation, "W2B.3: the payload stays a permutation of 0..N-1");
		Expect(bPayloadMatchesKeys,
			"W2B.3: every payload entry still points at the key it was swapped with");
	}

	// ── D.5: the shader markers (the CPU cannot see the GLSL otherwise) ─────────────────────
	Expect(Maho::KVfxSimulateGlsl.rfind("#version 450", 0) == 0u
			&& Maho::KVfxSortKeyGenGlsl.rfind("#version 450", 0) == 0u
			&& Maho::KVfxBitonicSortGlsl.rfind("#version 450", 0) == 0u
			&& Maho::KVfxDrawIndirectArgsGlsl.rfind("#version 450", 0) == 0u,
		"W2B.3: all four kernels are GLSL 450");
	Expect(Maho::KVfxSimulateGlsl.find("local_size_x = 64") != std::string_view::npos
			&& Maho::KVfxSimulateGlsl.find("atomicAdd(AliveCounts[0]") != std::string_view::npos
			&& Maho::KVfxSimulateGlsl.find("VfxResolveCollisions") != std::string_view::npos,
		"W2B.3: pass 1 has the 64-wide group, the atomic compaction and all three collision resolvers");
	// The six storage declarations and the push constant now come from `.block` files, so they are spliced
	// into the assembled source instead of sitting in the snippet literal: the assertion has to look at what
	// the compiler actually receives.
	const std::string SimulateSource =
		Maho::BuildVfxKernelSource(Maho::KVfxSimulateGlsl, Maho::KVfxSimulateGlslBlocks);
	Expect(SimulateSource.find("binding = 12") != std::string::npos
			&& SimulateSource.find("binding = 17") != std::string::npos
			&& SimulateSource.find("binding = 4") != std::string::npos
			&& SimulateSource.find("binding = 5") != std::string::npos,
		"W2B.3: the simulate kernel declares the SSBO band 12..17 and both sampled textures 4/5");
	const std::string BitonicSource =
		Maho::BuildVfxKernelSource(Maho::KVfxBitonicSortGlsl, Maho::KVfxBitonicSortGlslBlocks);
	Expect(BitonicSource.find("layout(push_constant") != std::string::npos
			&& Maho::KVfxDrawIndirectArgsGlsl.find("DrawArgs[1] = Alive;") != std::string_view::npos
			&& Maho::KVfxDrawIndirectArgsGlsl.find("DrawArgs[0] = 6u;") != std::string_view::npos,
		"W2B.3: the bitonic stage descriptor is a push constant and pass 3 writes indexCount 6");
	Expect(Maho::KVfxSoftParticleFragmentGlsl.find(Maho::KVfxSoftParticleFragmentMarker)
			!= std::string_view::npos,
		"W2B.3: KVfxSoftParticleFragmentGlsl carries the standard fade clamp");

	// ── D.6: the soft-particle fade formula ──────────────────────────────────────────────────
	Expect(W2BNear(W2BSoftFadeCpu(10.0f, 9.0f, 2.0f), 0.5f, 1.0e-6f),
		"W2B.3: a particle 1 m in front of a 2 m fade band is at 50% alpha");
	Expect(W2BSoftFadeCpu(10.0f, 10.0f, 2.0f) == 0.0f,
		"W2B.3: a particle touching the scene surface fades to exactly 0 (no intersection line)");
	Expect(W2BSoftFadeCpu(10.0f, 8.0f, 2.0f) == 1.0f,
		"W2B.3: a particle more than the fade distance in front is fully opaque");
	Expect(W2BSoftFadeCpu(10.0f, 100.0f, 2.0f) == 0.0f,
		"W2B.3: a particle BEHIND the scene is clamped to 0 (never a negative alpha)");
	Expect(W2BSoftFadeCpu(10.0f, 9.0f, 0.0f) == 1.0f,
		"W2B.3: a zero fade distance is the pre-Wave-2B hard edge");

	// ── D.7: the CPU twin of the spawn kernel is a REAL oracle (same stream, same draws) ────
	{
		FGpuVfxEmitterUniform Uniform;
		Uniform.ParticleCapacity = 256u;
		Uniform.Seed             = 0xDEADBEEFu;
		Uniform.Origin           = FVec4{ 1.0f, 2.0f, 3.0f, 0.0f };
		Uniform.LifetimeSpeed    = FVec4{ 0.5f, 1.5f, 2.0f, 4.0f };
		Uniform.Shape            = FVec4{ 0.3f, 0.1f, 0.5f, 0.4f };
		Uniform.ColorStart       = FVec4{ 1.0f, 0.5f, 0.25f, 1.0f };
		Uniform.ColorEnd         = FVec4{ 0.0f, 0.0f, 0.0f, 0.0f };

		const FGpuVfxParticle First  = Maho::VfxSpawnParticleCpu(0u, Uniform);
		const FGpuVfxParticle Second = Maho::VfxSpawnParticleCpu(0u, Uniform);
		const FGpuVfxParticle Other  = Maho::VfxSpawnParticleCpu(1u, Uniform);
		Expect(std::memcmp(&First, &Second, sizeof(FGpuVfxParticle)) == 0,
			"W2B.3: the CPU spawn twin is deterministic for one slot");
		Expect(std::memcmp(&First, &Other, sizeof(FGpuVfxParticle)) != 0,
			"W2B.3: ... and a different slot draws a different particle");
		Expect(First.Age == 0.0f && First.Alive == Maho::KVfxParticleAliveValue
				&& First.Position.X == 1.0f && First.Position.Y == 2.0f
				&& First.Position.Z == 3.0f,
			"W2B.3: a fresh particle starts at the emitter origin, age 0, flagged alive");
		Expect(First.Lifetime >= 0.5f && First.Lifetime <= 1.5f && First.Size == 0.3f
				&& First.SeedUnit >= 0.0f && First.SeedUnit < 1.0f,
			"W2B.3: the spawn draws stay inside their declared ranges");

		// One integration step of a particle AT REST: the analytic gravity delta. (A spawned particle
		// carries an initial cone velocity, so it is the wrong probe for a pure `-g*dt^2` assertion.)
		FGpuVfxEmitterUniform Frame = Uniform;
		Frame.Timing  = FVec4{ 0.5f, 0.5f, 0.0f, 0.0f };
		Frame.Gravity = FVec4{ 0.0f, -9.81f, 0.0f, 0.0f };

		FGpuVfxParticle AtRest;
		AtRest.Position = FVec3{ 0.0f, 10.0f, 0.0f };
		AtRest.Velocity = FVec3{ 0.0f, 0.0f, 0.0f };
		AtRest.Lifetime = 10.0f;
		AtRest.Size     = 0.3f;
		AtRest.Alive    = Maho::KVfxParticleAliveValue;

		const FGpuVfxParticle Dropped = Maho::VfxSimulateParticleCpu(AtRest, Frame);
		Expect(W2BNear(Dropped.Position.Y - 10.0f, -9.81f * 0.25f, 1.0e-5f),
			"W2B.3: the CPU twin's gravity step is the analytic -g*dt^2 after v += g*dt");
		Expect(W2BNear(Dropped.Age, 0.5f, 1.0e-6f) && Dropped.Size < AtRest.Size,
			"W2B.3: the step advances the age and lerps the size toward SizeEnd");

		const FGpuVfxParticle Stepped = Maho::VfxSimulateParticleCpu(First, Frame);
		Expect(Stepped.Velocity.Y < First.Velocity.Y,
			"W2B.3: a spawned particle is pulled down by the same step");

		// A lifetime that expires returns the particle UN-integrated (the kernel's early-out).
		FGpuVfxParticle Dying = First;
		Dying.Lifetime        = 0.25f;
		const FGpuVfxParticle Dead = Maho::VfxSimulateParticleCpu(Dying, Frame);
		Expect(Dead.Alive == Maho::KVfxParticleDeadValue && Dead.Position.Y == Dying.Position.Y && Dead.Age == Dying.Age,
			"W2B.3: a particle that dies this frame is NOT integrated (the kernel returns early)");
	}
}

// ════════════════════════════════════════════════════════════════════════════════════════════════
// E. The REAL device: 65,536 particles, four physics scenes, the whole chain
// ════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief Every GPU object the device block owns (so a failure path leaks nothing).
struct FW2BVfxGpuHandles
{
	Maho::FRHIBufferHandle ParticleRead    = {};
	Maho::FRHIBufferHandle AliveIndexRead  = {};
	Maho::FRHIBufferHandle AliveCountRead  = {};
	Maho::FRHIBufferHandle KeyRead         = {};
	Maho::FRHIBufferHandle SortedIndexRead = {};
	Maho::FRHIBufferHandle ArgsRead        = {};
	Maho::FRHITextureHandle SdfTexture     = {};
	Maho::FRHITextureHandle DepthTexture   = {};
};

/// @brief Releases every handle of the fixture (idempotent; a `{}` handle is skipped).
inline void W2BReleaseGpuHandles(Maho::IRHI& RHI, FW2BVfxGpuHandles& Handles)
{
	const std::array<Maho::FRHIBufferHandle, 6> Buffers = { Handles.ParticleRead,
		Handles.AliveIndexRead, Handles.AliveCountRead, Handles.KeyRead, Handles.SortedIndexRead,
		Handles.ArgsRead };
	for (const Maho::FRHIBufferHandle& Buffer : Buffers)
	{
		if (Buffer.IsValid())
		{
			RHI.DestroyBuffer(Buffer);
		}
	}
	if (Handles.SdfTexture.IsValid())
	{
		RHI.DestroyTexture(Handles.SdfTexture);
	}
	if (Handles.DepthTexture.IsValid())
	{
		RHI.DestroyTexture(Handles.DepthTexture);
	}
	Handles = FW2BVfxGpuHandles{};
}

/// @brief One device run's readback: every observable buffer the chain produces.
struct FW2BVfxRunResult
{
	std::uint32_t                    AliveCount     = 0;
	std::uint32_t                    PublishedCount = 0;
	FGpuVfxDrawIndirectArgs          Args{};
	std::vector<FGpuVfxParticle>     Particles;
	std::vector<std::uint32_t>       AliveIndices;
	std::vector<std::uint32_t>       Keys;
	std::vector<std::uint32_t>       SortedIndices;
};

/// @brief Creates a host-readable readback buffer (`GpuToCpu`, `TransferDst`).
[[nodiscard]] inline Maho::FRHIBufferHandle W2BMakeReadback(Maho::IRHI& RHI, std::uint64_t Bytes,
	std::string_view Name)
{
	Maho::FRHIBufferDesc Desc{};
	Desc.SizeBytes = Bytes;
	Desc.Usage     = Maho::ERHIBufferUsage::TransferDst;
	Desc.Memory    = Maho::ERHIMemoryUsage::GpuToCpu;
	Desc.DebugName = Name;
	return RHI.CreateBuffer(Desc);
}

/// @brief Bakes a sphere's signed distance into an `R8_UNorm` 3D texture the compute pass can sample.
///
/// `texel = 0.5 + 0.5 * distance / halfExtent`, which is exactly the decode the kernel performs, so the
/// CPU can predict the field without a second convention drifting in.
[[nodiscard]] inline bool W2BBuildSphereSdf(Maho::IRHI& RHI, std::uint32_t Resolution,
	float HalfExtent, float Radius, Maho::FRHITextureHandle& OutTexture, std::string_view Name)
{
	Maho::FRHITextureDesc Desc{};
	Desc.Width     = Resolution;
	Desc.Height    = Resolution;
	Desc.Depth     = Resolution;
	Desc.Format    = Maho::ERHIFormat::R8_UNorm;
	Desc.Usage     = Maho::ERHITextureUsage::Sampled | Maho::ERHITextureUsage::TransferDst;
	Desc.Dimension = Maho::ERHITextureDimension::Texture3D;
	Desc.DebugName = Name;

	OutTexture = RHI.CreateTexture(Desc);
	if (!OutTexture.IsValid())
	{
		return false;
	}

	const std::uint32_t TexelCount = Resolution * Resolution * Resolution;
	std::vector<std::byte> Texels(TexelCount);
	const float TexelSize = (2.0f * HalfExtent) / static_cast<float>(Resolution);
	for (std::uint32_t Z = 0; Z < Resolution; ++Z)
	{
		for (std::uint32_t Y = 0; Y < Resolution; ++Y)
		{
			for (std::uint32_t X = 0; X < Resolution; ++X)
			{
				const FVec3 Position{
					(static_cast<float>(X) + 0.5f) * TexelSize - HalfExtent,
					(static_cast<float>(Y) + 0.5f) * TexelSize - HalfExtent,
					(static_cast<float>(Z) + 0.5f) * TexelSize - HalfExtent };
				const float Distance = Position.Length() - Radius;
				const float Encoded  = std::clamp(0.5f + (0.5f * Distance / HalfExtent), 0.0f, 1.0f);
				const auto  Byte     = static_cast<std::uint8_t>(Encoded * 255.0f + 0.5f);
				Texels[(static_cast<std::size_t>(Z) * Resolution + Y) * Resolution + X]
					= static_cast<std::byte>(Byte);
			}
		}
	}
	return RHI.UploadTexture(OutTexture, std::span<const std::byte>(Texels));
}

/// @brief Creates a 1x1 linear-depth texture holding one constant value (a flat depth "wall").
[[nodiscard]] inline bool W2BMakeConstantDepth(Maho::IRHI& RHI, float Depth,
	Maho::FRHITextureHandle& OutTexture, std::string_view Name)
{
	Maho::FRHITextureDesc Desc{};
	Desc.Width     = 1u;
	Desc.Height    = 1u;
	Desc.Format    = Maho::ERHIFormat::R32_SFloat;
	Desc.Usage     = Maho::ERHITextureUsage::Sampled | Maho::ERHITextureUsage::TransferDst;
	Desc.DebugName = Name;
	OutTexture     = RHI.CreateTexture(Desc);
	if (!OutTexture.IsValid())
	{
		return false;
	}
	std::array<std::byte, sizeof(float)> Pixel{};
	std::memcpy(Pixel.data(), &Depth, sizeof(float));
	return RHI.UploadTexture(OutTexture, std::span<const std::byte>(Pixel));
}

/// @brief Records `Frames` particle frames (optionally after a device-side reset), then reads it all back.
[[nodiscard]] inline bool W2BRecordRun(Maho::IRHI& RHI, FVfxGpuPipeline& Pipeline,
	const FGpuVfxEmitterUniform& ResetUniform, std::span<const FGpuVfxEmitterUniform> Frames,
	bool bResetFirst, FW2BVfxGpuHandles& Handles, std::uint32_t ParticleCount,
	std::uint32_t SortCapacity, FW2BVfxRunResult& Out)
{
	RHI.BeginFrameSlot(0);
	Maho::IRHICommandList* List = RHI.AcquireCommandList(0, 0);
	if (List == nullptr)
	{
		return false;
	}

	List->Begin();
	// Every recorded chain gets its OWN uniform ring slot: a persistently mapped block may not be
	// rewritten for work that is still queued in the same submission (the kernels would all read the
	// last frame's parameters -- the exact bug this ring exists to prevent).
	std::uint32_t Slot = 0u;
	if (bResetFirst)
	{
		if (!Pipeline.RecordReset(*List, ResetUniform, Slot))
		{
			List->End();
			return false;
		}
		++Slot;
	}
	for (const FGpuVfxEmitterUniform& Frame : Frames)
	{
		if (Slot >= Maho::KVfxGpuUniformRingSlots || !Pipeline.RecordFrame(*List, Frame, Slot))
		{
			List->End();
			return false;
		}
		++Slot;
	}
	if (!Pipeline.RecordTransferSrcBarriers(*List))
	{
		List->End();
		return false;
	}

	const std::uint64_t ParticleBytes  = static_cast<std::uint64_t>(ParticleCount)
		* sizeof(FGpuVfxParticle);
	const std::uint64_t IndexBytes     = static_cast<std::uint64_t>(ParticleCount)
		* sizeof(std::uint32_t);
	const std::uint64_t SortBytes      = static_cast<std::uint64_t>(SortCapacity)
		* sizeof(std::uint32_t);
	const std::uint64_t CountBytes     = static_cast<std::uint64_t>(Maho::KVfxGpuAliveCountWordCount)
		* sizeof(std::uint32_t);

	List->BufferBarrier(Handles.ParticleRead, Maho::ERHIBufferState::Undefined,
		Maho::ERHIBufferState::TransferDst);
	List->BufferBarrier(Handles.AliveIndexRead, Maho::ERHIBufferState::Undefined,
		Maho::ERHIBufferState::TransferDst);
	List->BufferBarrier(Handles.AliveCountRead, Maho::ERHIBufferState::Undefined,
		Maho::ERHIBufferState::TransferDst);
	List->BufferBarrier(Handles.KeyRead, Maho::ERHIBufferState::Undefined,
		Maho::ERHIBufferState::TransferDst);
	List->BufferBarrier(Handles.SortedIndexRead, Maho::ERHIBufferState::Undefined,
		Maho::ERHIBufferState::TransferDst);
	List->BufferBarrier(Handles.ArgsRead, Maho::ERHIBufferState::Undefined,
		Maho::ERHIBufferState::TransferDst);

	List->CopyBuffer(Pipeline.GetParticleBuffer(), Handles.ParticleRead, ParticleBytes);
	List->CopyBuffer(Pipeline.GetAliveIndexBuffer(), Handles.AliveIndexRead, IndexBytes);
	List->CopyBuffer(Pipeline.GetAliveCountBuffer(), Handles.AliveCountRead, CountBytes);
	List->CopyBuffer(Pipeline.GetSortKeyBuffer(), Handles.KeyRead, SortBytes);
	List->CopyBuffer(Pipeline.GetSortedIndexBuffer(), Handles.SortedIndexRead, SortBytes);
	List->CopyBuffer(Pipeline.GetDrawArgsBuffer(), Handles.ArgsRead,
		sizeof(FGpuVfxDrawIndirectArgs));
	List->End();

	{
		const Maho::FRHICommandListHandle HandlesToSubmit[1] = { List->GetHandle() };
		if (!RHI.SubmitFrameAndPresent(0,
				std::span<const Maho::FRHICommandListHandle>(HandlesToSubmit, 1),
				Maho::FRHITextureHandle{}))
		{
			return false;
		}
	}
	RHI.WaitIdle();

	Out.Particles.resize(ParticleCount);
	Out.AliveIndices.assign(ParticleCount, 0u);
	Out.Keys.assign(SortCapacity, 0u);
	Out.SortedIndices.assign(SortCapacity, 0u);
	std::array<std::uint32_t, Maho::KVfxGpuAliveCountWordCount> Counts{};

	return RHI.ReadbackBuffer(Handles.ParticleRead, std::as_writable_bytes(std::span<FGpuVfxParticle>(
			   Out.Particles)))
		&& RHI.ReadbackBuffer(Handles.AliveIndexRead,
			std::as_writable_bytes(std::span<std::uint32_t>(Out.AliveIndices)))
		&& RHI.ReadbackBuffer(Handles.AliveCountRead, std::as_writable_bytes(
			   std::span<std::uint32_t>(Counts)))
		&& RHI.ReadbackBuffer(Handles.KeyRead,
			std::as_writable_bytes(std::span<std::uint32_t>(Out.Keys)))
		&& RHI.ReadbackBuffer(Handles.SortedIndexRead,
			std::as_writable_bytes(std::span<std::uint32_t>(Out.SortedIndices)))
		&& RHI.ReadbackBuffer(Handles.ArgsRead, std::as_writable_bytes(
			   std::span<FGpuVfxDrawIndirectArgs>(&Out.Args, 1u)))
		&& [&Counts, &Out]()
		{
			Out.AliveCount     = Counts[0];
			Out.PublishedCount = Counts[1];
			return true;
		}();
}

/// @brief A view-projection whose `clip.w` IS the linear view depth (camera at the origin, looking `+Z`).
///
/// Exactly the convention the compute kernel and the soft-particle snippet share: `clip.w = p.z - C.z`
/// for a camera at `C` looking down `+Z`. The `m[2][3] = +1` term is the left-handed form on purpose --
/// the right-handed one would make `clip.w = -z`, and the kernel's `clip.w > 0` guard would then skip
/// every particle in front of the camera (which is how this assertion first failed).
[[nodiscard]] inline Maho::FMat4 W2BMakePerspectiveDepth(float FieldOfViewRad, float Aspect,
	float NearPlane, float FarPlane)
{
	Maho::FMat4 Projection{};
	const float TanHalf = std::tan(FieldOfViewRad * 0.5f);
	Projection.At(0, 0) = 1.0f / (Aspect * TanHalf);
	Projection.At(1, 1) = 1.0f / TanHalf;
	Projection.At(2, 2) = FarPlane / (FarPlane - NearPlane);
	Projection.At(2, 3) = 1.0f;
	Projection.At(3, 2) = -(FarPlane * NearPlane) / (FarPlane - NearPlane);
	return Projection;
}

/// @brief Builds one frame's uniform block with every field the scenes care about set explicitly.
[[nodiscard]] inline FGpuVfxEmitterUniform W2BMakeUniform(std::uint32_t Capacity, std::uint32_t Seed,
	const FVec3& Origin, const FVec3& Gravity, float DeltaSeconds, float Elapsed, float CurlStrength,
	std::uint32_t Flags, std::uint32_t SortMode, std::uint32_t CollisionFlags)
{
	FGpuVfxEmitterUniform Uniform;
	Uniform.Timing            = FVec4{ DeltaSeconds, Elapsed, CurlStrength, 0.1f };
	Uniform.LifetimeSpeed     = FVec4{ 0.02f, 5.0f, 1.0f, 60.0f };
	Uniform.Shape             = FVec4{ 0.25f, 0.05f, 1.2f, 0.6f };
	Uniform.ColorStart        = FVec4{ 1.0f, 0.6f, 0.2f, 1.0f };
	Uniform.ColorEnd          = FVec4{ 0.2f, 0.1f, 0.4f, 0.0f };
	Uniform.Origin            = FVec4{ Origin, 0.0f };
	Uniform.Gravity           = FVec4{ Gravity, 0.0f };
	Uniform.CameraPosition    = FVec4{ 0.0f, 40.0f, 0.0f, 0.0f };
	Uniform.CameraDirection   = FVec4{ 0.0f, 0.0f, 1.0f, 0.0f };
	Uniform.CollisionPlane    = FVec4{ 0.0f, 1.0f, 0.0f, 0.0f };
	Uniform.SdfBounds         = FVec4{ 0.0f, 0.0f, 0.0f, 16.0f };
	Uniform.ViewProj          = Maho::FMat4::Identity();
	Uniform.ParticleCapacity  = Capacity;
	Uniform.Seed              = Seed;
	Uniform.SortMode          = SortMode;
	Uniform.SortTieBreakBits  = 0u; // the pipeline fills in log2(SortCapacity)
	Uniform.CollisionFlags    = CollisionFlags;
	Uniform.SpawnBudget       = 0u;
	Uniform.Flags             = Flags;
	Uniform.SoftParticleDepthFadeDistance = 1.0f;
	return Uniform;
}

inline void TestW2BVfxDevice()
{
	Maho::FModuleManager Modules;
	Modules.SetShadowCopyEnabled(true);

	// `Render` declares `RHI` / `Platform` / `Log`, and `RHI` declares `Config` (which resolves through
	// `Paths`), so the batch names the whole chain.
	const std::array<std::string_view, 8> Batch{ "Render", "RHI", "Platform", "Log", "Config", "Paths",
		"ShaderProgram", "ShaderProgramCompiler" };
	const bool bInstalled = Modules.InstallBatch(Batch) && Modules.IsInstalled("RHI")
		&& Modules.IsInstalled("Render") && Modules.IsInstalled("Platform");
	Maho::IRHI*           RHI      = Maho::GetRHI();
	Maho::IRenderService* Render   = Maho::GetRenderService();
	Maho::IPlatform*      Platform = Maho::GetPlatform();

	if (!bInstalled || RHI == nullptr || Render == nullptr || Platform == nullptr)
	{
		std::printf("[W2B.3] SKIP: no headless Vulkan device on this machine (RHI=%p Render=%p "
					"Platform=%p)\n",
			static_cast<void*>(RHI), static_cast<void*>(Render), static_cast<void*>(Platform));
		std::fflush(stdout);
		Modules.UninstallAll();
		return;
	}

	Maho::FWindowDesc WindowDesc{};
	WindowDesc.Title     = "Maho W2B.3 GPU particle headless probe";
	WindowDesc.Width     = 320u;
	WindowDesc.Height    = 200u;
	WindowDesc.bHeadless = true;
	Expect(Platform->CreateWindow(WindowDesc) && Platform->IsHeadless(),
		"W2B.3: a headless Platform window was created (no OS window, no pump thread)");

	Expect(RHI->InitializeForPlatform(2u, 2u),
		"W2B.3: IRHI::InitializeForPlatform(2 slots, 2 workers) created a REAL Vulkan device");
	if (!RHI->IsInitialized())
	{
		std::printf("[W2B.3] SKIP: the Vulkan device could not be initialized on this machine\n");
		std::fflush(stdout);
		Platform->DestroyWindow();
		Modules.UninstallAll();
		return;
	}

	const Maho::FRHINativeVulkanHandles Native = RHI->GetNativeVulkanHandles();
	Expect(Native.Instance != nullptr && Native.PhysicalDevice != nullptr && Native.Device != nullptr,
		"W2B.3: the device published its native Vulkan handles (this is not a stub)");

	const std::uint64_t ValidationErrorsBefore   = RHI->GetValidationErrorCount();
	const std::uint64_t ValidationWarningsBefore = RHI->GetValidationWarningCount();
	const std::uint64_t BlockingUploadsBefore    = RHI->GetBlockingUploadCount();

	FW2BVfxGpuHandles Handles;
	FVfxGpuPipeline   Pipeline;
	bool              bPipelineValid = false;

	constexpr std::uint32_t KParticleCount = 65536u;

	// ── E.1: the textures + the four-kernel pipeline ────────────────────────────────────────
	{
		Expect(W2BBuildSphereSdf(*RHI, 32u, 16.0f, 8.0f, Handles.SdfTexture,
				   "W2B3.SphereSdf"),
			"W2B.3: a 32^3 R8_UNorm sphere SDF volume was baked and uploaded");
		Expect(W2BMakeConstantDepth(*RHI, 10.0f, Handles.DepthTexture, "W2B3.FlatDepth"),
			"W2B.3: a 1x1 R32_SFloat linear-depth 'wall' at 10 m was uploaded");

		FVfxGpuPipelineDesc Desc;
		Desc.MaxParticles     = KParticleCount;
		Desc.DebugName        = "Maho.Sandbox.Wave2B.GpuVfx";
		Desc.SdfTexture       = Handles.SdfTexture;
		Desc.SceneDepthTexture = Handles.DepthTexture;

		std::string CompileError;
		const bool  bInitialized = Pipeline.Initialize(*RHI, *Render, Desc, &CompileError);
		Expect(bInitialized,
			"W2B.3: the four GLSL 450 kernels compiled and the 6-SSBO pipeline was created");
		if (!bInitialized || !Pipeline.IsValid())
		{
			std::printf("[W2B.3] the GPU particle pipeline failed to initialize: %s\n",
				CompileError.c_str());
			std::fflush(stderr);
			Pipeline.Release();
			W2BReleaseGpuHandles(*RHI, Handles);
			Platform->DestroyWindow();
			Modules.UninstallAll();
			return;
		}
		bPipelineValid = true;

		Expect(Pipeline.GetMaxParticles() == KParticleCount
				&& Pipeline.GetSortCapacity() == KParticleCount
				&& Pipeline.GetSortTieBreakBits() == 16u
				&& Pipeline.GetSortPassCount() == 136u
				&& Pipeline.GetParticleGroupCount() == 1024u,
			"W2B.3: 65,536 particles resolve to 1024 workgroups / 136 bitonic stages / 16 index bits");
	}

	// ── E.2: the readback buffers ────────────────────────────────────────────────────────────
	{
		Handles.ParticleRead = W2BMakeReadback(*RHI,
			static_cast<std::uint64_t>(KParticleCount) * sizeof(FGpuVfxParticle), "W2B3.ParticleRead");
		Handles.AliveIndexRead = W2BMakeReadback(*RHI,
			static_cast<std::uint64_t>(KParticleCount) * sizeof(std::uint32_t), "W2B3.AliveRead");
		Handles.AliveCountRead = W2BMakeReadback(*RHI,
			static_cast<std::uint64_t>(Maho::KVfxGpuAliveCountWordCount) * sizeof(std::uint32_t),
			"W2B3.CountRead");
		Handles.KeyRead = W2BMakeReadback(*RHI,
			static_cast<std::uint64_t>(KParticleCount) * sizeof(std::uint32_t), "W2B3.KeyRead");
		Handles.SortedIndexRead = W2BMakeReadback(*RHI,
			static_cast<std::uint64_t>(KParticleCount) * sizeof(std::uint32_t), "W2B3.SortedRead");
		Handles.ArgsRead = W2BMakeReadback(*RHI, sizeof(FGpuVfxDrawIndirectArgs), "W2B3.ArgsRead");

		Expect(Handles.ParticleRead.IsValid() && Handles.AliveIndexRead.IsValid()
				&& Handles.AliveCountRead.IsValid() && Handles.KeyRead.IsValid()
				&& Handles.SortedIndexRead.IsValid() && Handles.ArgsRead.IsValid(),
			"W2B.3: the six readback buffers were created (all GpuToCpu / TransferDst)");
	}

	// ── E.3: scene 1 -- gravity + curl noise + ViewDistance sort, three frames ───────────────
	FW2BVfxRunResult RunA;
	{
		const std::uint32_t SortFlags = Maho::KVfxEmitterFlagCurlNoise;
		const FGpuVfxEmitterUniform Reset = W2BMakeUniform(KParticleCount, 0x5EED1234u,
			FVec3{ 0.0f, 40.0f, 0.0f }, FVec3{ 0.0f, -9.81f, 0.0f }, 0.05f, 0.0f, 2.0f, SortFlags,
			static_cast<std::uint32_t>(EVfxSortModeType::ViewDistance), 0u);
		std::array<FGpuVfxEmitterUniform, 3> Frames{};
		for (std::uint32_t Frame = 0; Frame < 3u; ++Frame)
		{
			Frames[Frame] = W2BMakeUniform(KParticleCount, 0x5EED1234u,
				FVec3{ 0.0f, 40.0f, 0.0f }, FVec3{ 0.0f, -9.81f, 0.0f }, 0.05f,
				0.05f * static_cast<float>(Frame + 1u), 2.0f, SortFlags,
				static_cast<std::uint32_t>(EVfxSortModeType::ViewDistance), 0u);
		}

		const std::uint64_t BlockingBefore = RHI->GetBlockingUploadCount();
		const bool bRan = W2BRecordRun(*RHI, Pipeline, Reset,
			std::span<const FGpuVfxEmitterUniform>(Frames.data(), Frames.size()), true, Handles,
			KParticleCount, Pipeline.GetSortCapacity(), RunA);
		Expect(bRan, "W2B.3: the 65,536-particle reset + 3 frames + full readback ran");
		Expect(RHI->GetBlockingUploadCount() == BlockingBefore,
			"W2B.3: the reset + three frames performed ZERO blocking uploads (uniform is CpuToGpu)");
	}

	// ── E.4: the indirect draw record is the GPU's own live count ────────────────────────────
	Expect(RunA.AliveCount > 0u && RunA.AliveCount <= KParticleCount,
		"W2B.3: the GPU compaction produced a live count inside the capacity");
	Expect(RunA.Args.InstanceCount == RunA.AliveCount,
		"W2B.3: HARD: VkDrawIndexedIndirectCommand::instanceCount == AliveCount (zero CPU readback)");
	Expect(RunA.Args.IndexCount == 6u && RunA.Args.FirstIndex == 0u
			&& RunA.Args.VertexOffset == 0 && RunA.Args.FirstInstance == 0u,
		"W2B.3: the rest of the indirect command is the standard 6-index billboard quad");
	Expect(RunA.AliveCount < KParticleCount,
		"W2B.3: some slots died during the three frames (the short lifetimes really expire)");
	Expect(RunA.PublishedCount == RunA.AliveCount,
		"W2B.3: the telemetry word published by pass 3 equals the counter it read");

	// ── E.5: the alive slot list is dense and in range ───────────────────────────────────────
	{
		std::vector<std::uint8_t> Seen(KParticleCount, 0u);
		bool  bInRange = true;
		bool  bUnique  = true;
		for (std::uint32_t Index = 0; Index < RunA.AliveCount; ++Index)
		{
			const std::uint32_t ParticleIndex = RunA.AliveIndices[Index];
			bInRange = bInRange && ParticleIndex < KParticleCount;
			if (bInRange)
			{
				bUnique = bUnique && Seen[ParticleIndex] == 0u;
				Seen[ParticleIndex] = 1u;
			}
		}
		Expect(bInRange, "W2B.3: every compacted slot index is inside the particle capacity");
		Expect(bUnique, "W2B.3: the atomic compaction produced NO duplicate slot (one atomic per slot)");
	}

	// ── E.6: the sort keys are STRICTLY increasing, and the payload stayed in sync ──────────
	{
		bool bStrict = true;
		bool bPayloadSync = true;
		const std::uint32_t TieMask = (1u << Pipeline.GetSortTieBreakBits()) - 1u;
		for (std::uint32_t Index = 0; Index + 1u < RunA.AliveCount; ++Index)
		{
			bStrict = bStrict && RunA.Keys[Index] < RunA.Keys[Index + 1u];
		}
		for (std::uint32_t Index = 0; Index < RunA.AliveCount; ++Index)
		{
			bPayloadSync = bPayloadSync
				&& (RunA.Keys[Index] & TieMask) == (RunA.SortedIndices[Index] & TieMask);
		}
		Expect(bStrict,
			"W2B.3: HARD: the sorted 32-bit keys are STRICTLY increasing over the live prefix");
		Expect(bPayloadSync,
			"W2B.3: every payload index still matches its key's low bits after 136 compare-exchanges");

		bool bPadding = true;
		for (std::uint32_t Index = RunA.AliveCount; Index < Pipeline.GetSortCapacity(); ++Index)
		{
			bPadding = bPadding && RunA.Keys[Index] == Maho::KVfxGpuPaddingSortKey;
		}
		Expect(bPadding,
			"W2B.3: the padded tail beyond AliveCount carries 0xFFFFFFFF (it sorts after every live key)");
	}

	// ── E.7: the keys really encode the view distance ────────────────────────────────────────
	{
		const std::uint32_t TieBits = Pipeline.GetSortTieBreakBits();
		bool  bBucketAgrees = true;
		bool  bDistanceOrder = true;
		float MinDistance = std::numeric_limits<float>::max();
		float MaxDistance = 0.0f;

		std::vector<float> SortedDistances(RunA.AliveCount);
		for (std::uint32_t Index = 0; Index < RunA.AliveCount; ++Index)
		{
			const std::uint32_t ParticleIndex = RunA.SortedIndices[Index];
			const FVec3 Position = RunA.Particles[ParticleIndex].Position;
			SortedDistances[Index] = W2BDistance(Position, FVec3{ 0.0f, 40.0f, 0.0f });
			MinDistance = (std::min)(MinDistance, SortedDistances[Index]);
			MaxDistance = (std::max)(MaxDistance, SortedDistances[Index]);
		}
		for (std::uint32_t Index = 0; Index < RunA.AliveCount; ++Index)
		{
			const std::uint32_t ParticleIndex = RunA.SortedIndices[Index];
			const std::uint32_t Expected = Maho::VfxGpuBuildSortKey(SortedDistances[Index],
				ParticleIndex, TieBits);
			// The GPU's `length()` is only specified to a few ULP, so a value sitting exactly on a bucket
			// boundary may land one bucket away: |delta| <= 1 is the correct assertion, an exact equality
			// would be a flaky test that grades the driver's sqrt instead of the pipeline.
			const std::int64_t Delta = static_cast<std::int64_t>(RunA.Keys[Index] >> TieBits)
				- static_cast<std::int64_t>(Expected >> TieBits);
			bBucketAgrees = bBucketAgrees && std::abs(Delta) <= 1;
		}
		for (std::uint32_t Index = 1; Index < RunA.AliveCount; ++Index)
		{
			// The key quantises the ORDERED FLOAT BITS to 16 depth bits, so one bucket is 65536 ULP
			// wide at the particle's OWN magnitude (2 m at a 300 m distance, 2 mm at 0.3 m). A pair is
			// therefore allowed to cross at most one such bucket -- a linear `spread / 65536` bound
			// would be off by two orders of magnitude and would fail on a perfectly correct sort.
			const float Magnitude = (std::max)(std::fabs(SortedDistances[Index]),
				std::fabs(SortedDistances[Index - 1u]));
			const float BucketWidth = 65536.0f * std::numeric_limits<float>::epsilon() * Magnitude;
			bDistanceOrder = bDistanceOrder
				&& SortedDistances[Index] <= SortedDistances[Index - 1u] + (2.0f * BucketWidth) + 1.0e-6f;
		}
		Expect(bBucketAgrees,
			"W2B.3: HARD: every GPU sort key matches the CPU's view-distance bucket (+/-1 LSB)");
		Expect(bDistanceOrder,
			"W2B.3: the sorted payload is far-to-near by construction (within one depth bucket)");
		Expect(MaxDistance > MinDistance,
			"W2B.3: the fixture really spans a range of view distances");

		std::vector<std::uint32_t> Buckets(RunA.AliveCount);
		for (std::uint32_t Index = 0; Index < RunA.AliveCount; ++Index)
		{
			Buckets[Index] = RunA.Keys[Index] >> TieBits;
		}
		std::sort(Buckets.begin(), Buckets.end());
		const auto UniqueEnd = std::unique(Buckets.begin(), Buckets.end());
		// A 16-bit depth field over the ORDERED FLOAT BITS is not a linear 16-bit scale: at a ~9 m
		// distance one bucket is already ~7 cm wide, so a 9 m cloud spans tens of buckets, not thousands.
		// The invariant that really matters (65,536 DISTINCT keys) is asserted right above by the strict
		// monotonicity check; this one only proves the depth field is not a constant.
		Expect(static_cast<std::uint32_t>(UniqueEnd - Buckets.begin()) >= 32u,
			"W2B.3: the keys spread over tens of depth buckets (the sort is not degenerate)");
	}

	// ── E.8: the particle state matches the CPU twin (spawn + integrate, field for field) ─────
	{
		const std::uint32_t SortFlags = Maho::KVfxEmitterFlagCurlNoise;
		const FGpuVfxEmitterUniform Reset = W2BMakeUniform(KParticleCount, 0x5EED1234u,
			FVec3{ 0.0f, 40.0f, 0.0f }, FVec3{ 0.0f, -9.81f, 0.0f }, 0.05f, 0.0f, 2.0f, SortFlags,
			static_cast<std::uint32_t>(EVfxSortModeType::ViewDistance), 0u);

		float WorstPosition = 0.0f;
		float WorstAge      = 0.0f;
		float WorstSize     = 0.0f;
		float WorstColor    = 0.0f;
		bool  bFlagsAgree   = true;
		float MeanDeltaY    = 0.0f;

		for (std::uint32_t Index = 0; Index < KParticleCount; ++Index)
		{
			FGpuVfxParticle Expected = Maho::VfxSpawnParticleCpu(Index, Reset);
			for (std::uint32_t Frame = 0; Frame < 3u; ++Frame)
			{
				FGpuVfxEmitterUniform FrameUniform = Reset;
				FrameUniform.Timing = FVec4{ 0.05f, 0.05f * static_cast<float>(Frame + 1u), 2.0f, 0.1f };
				Expected = Maho::VfxSimulateParticleCpu(Expected, FrameUniform);
			}

			const FGpuVfxParticle& Actual = RunA.Particles[Index];
			WorstPosition = (std::max)(WorstPosition, W2BDistance(Actual.Position, Expected.Position));
			WorstAge      = (std::max)(WorstAge, std::fabs(Actual.Age - Expected.Age));
			WorstSize     = (std::max)(WorstSize, std::fabs(Actual.Size - Expected.Size));
			WorstColor    = (std::max)(WorstColor,
				(std::max)({ std::fabs(Actual.Color.X - Expected.Color.X),
					std::fabs(Actual.Color.Y - Expected.Color.Y),
					std::fabs(Actual.Color.Z - Expected.Color.Z),
					std::fabs(Actual.Color.W - Expected.Color.W) }));
			bFlagsAgree = bFlagsAgree && Actual.Alive == Expected.Alive;
			MeanDeltaY += (Actual.Position.Y - Expected.Position.Y);
		}
		MeanDeltaY /= static_cast<float>(KParticleCount);

		// Why 1e-3 m and not 1e-6: GLSL specifies `sqrt` / `cos` to a few ULP (they are NOT correctly
		// rounded), so after three frames at positions up to ~50 m the two implementations legitimately
		// diverge by ~1e-4 m. The measured maxima are printed on the pass path too, so the tolerance can
		// only ever be tightened with evidence, never loosened silently.
		Expect(WorstPosition < 1.0e-3f,
			"W2B.3: HARD: GPU positions match the CPU twin within 1e-3 m over 65,536 particles");
		Expect(WorstAge < 1.0e-5f, "W2B.3: the GPU age matches the CPU twin within 1e-5 s");
		Expect(WorstSize < 1.0e-5f, "W2B.3: the age-fraction size lerp matches within 1e-5 m");
		Expect(WorstColor < 1.0e-5f, "W2B.3: the age-fraction colour lerp matches within 1e-5");
		Expect(bFlagsAgree, "W2B.3: the alive / dead classification agrees slot for slot");
		Expect(std::fabs(MeanDeltaY) < 1.0e-4f,
			"W2B.3: the mean position error is centred on zero (no systematic drift)");
		Expect(WorstPosition < 1.0e-3f,
			"W2B.3: the GPU gravity + curl-noise trajectory is the CPU twin's, particle for particle");

		if (WorstPosition >= 1.0e-3f)
		{
			std::fprintf(stderr, "[W2B.3] worst CPU/GPU deltas: pos=%g age=%g size=%g color=%g\n",
				static_cast<double>(WorstPosition), static_cast<double>(WorstAge),
				static_cast<double>(WorstSize), static_cast<double>(WorstColor));
		}
		else
		{
			std::printf("[W2B.3] 65,536 particles GPU vs CPU twin: maxPos=%.3e m maxAge=%.3e s "
						"maxSize=%.3e m maxColor=%.3e\n",
				static_cast<double>(WorstPosition), static_cast<double>(WorstAge),
				static_cast<double>(WorstSize), static_cast<double>(WorstColor));
			std::fflush(stdout);
		}
	}

	// ── E.9: determinism on the device (the same scene twice is byte-identical) ──────────────
	{
		const std::uint32_t SortFlags = Maho::KVfxEmitterFlagCurlNoise;
		const FGpuVfxEmitterUniform Reset = W2BMakeUniform(KParticleCount, 0x5EED1234u,
			FVec3{ 0.0f, 40.0f, 0.0f }, FVec3{ 0.0f, -9.81f, 0.0f }, 0.05f, 0.0f, 2.0f, SortFlags,
			static_cast<std::uint32_t>(EVfxSortModeType::ViewDistance), 0u);
		std::array<FGpuVfxEmitterUniform, 3> Frames{};
		for (std::uint32_t Frame = 0; Frame < 3u; ++Frame)
		{
			Frames[Frame] = W2BMakeUniform(KParticleCount, 0x5EED1234u,
				FVec3{ 0.0f, 40.0f, 0.0f }, FVec3{ 0.0f, -9.81f, 0.0f }, 0.05f,
				0.05f * static_cast<float>(Frame + 1u), 2.0f, SortFlags,
				static_cast<std::uint32_t>(EVfxSortModeType::ViewDistance), 0u);
		}

		FW2BVfxRunResult Repeat;
		const bool bRan = W2BRecordRun(*RHI, Pipeline, Reset,
			std::span<const FGpuVfxEmitterUniform>(Frames.data(), Frames.size()), true, Handles,
			KParticleCount, Pipeline.GetSortCapacity(), Repeat);
		Expect(bRan, "W2B.3: the determinism run replayed the whole chain");
		Expect(Repeat.AliveCount == RunA.AliveCount && Repeat.Args.InstanceCount == RunA.Args.InstanceCount,
			"W2B.3: the replay produced the same live count");
		Expect(Repeat.Particles.size() == RunA.Particles.size()
				&& std::memcmp(Repeat.Particles.data(), RunA.Particles.data(),
					   RunA.Particles.size() * sizeof(FGpuVfxParticle)) == 0,
			"W2B.3: HARD: two device runs over the same input are BYTE-identical particles");
		Expect(Repeat.Keys.size() == RunA.Keys.size()
				&& std::memcmp(Repeat.Keys.data(), RunA.Keys.data(),
					   RunA.Keys.size() * sizeof(std::uint32_t)) == 0,
			"W2B.3: HARD: the sorted key array is BYTE-identical (the atomic order cannot leak out)");
		Expect(Repeat.SortedIndices.size() == RunA.SortedIndices.size()
				&& std::memcmp(Repeat.SortedIndices.data(), RunA.SortedIndices.data(),
					   RunA.SortedIndices.size() * sizeof(std::uint32_t)) == 0,
			"W2B.3: HARD: the sorted payload permutation is BYTE-identical frame to frame");
	}

	// ── E.10: scene 2 -- plane collision keeps every particle above the floor ────────────────
	FW2BVfxRunResult RunPlane;
	{
		// Falling from 1 m with the cone almost closed: a +Y cone can only throw particles UP, so a
		// plane test that never gets below the plane would grade nothing. 12 frames of 0.1 s is enough
		// for gravity to reach the floor (-4.4 m/s) and bounce.
		FGpuVfxEmitterUniform Reset = W2BMakeUniform(KParticleCount, 0x11u, FVec3{ 0.0f, 1.0f, 0.0f },
			FVec3{ 0.0f, -9.81f, 0.0f }, 0.1f, 0.0f, 0.0f, 0u, 0u,
			Maho::VfxGpuCollisionFlags(EVfxGpuCollisionFlagType::Plane));
		// A long lifetime on purpose: a slot that dies on this scene would freeze where it died (the
		// kernel's early-out keeps the last position), and the "everything ended up above the plane"
		// assertion would then be grading a corpse instead of the resolver.
		Reset.LifetimeSpeed = FVec4{ 100.0f, 200.0f, 0.0f, 0.5f };
		Reset.Shape         = FVec4{ 0.25f, 0.05f, 0.30f, 0.6f };

		std::array<FGpuVfxEmitterUniform, 12> Frames{};
		for (std::uint32_t Frame = 0; Frame < 12u; ++Frame)
		{
			Frames[Frame] = Reset;
			Frames[Frame].Timing = FVec4{ 0.1f, 0.1f * static_cast<float>(Frame + 1u), 0.0f, 0.1f };
		}
		const bool bRan = W2BRecordRun(*RHI, Pipeline, Reset,
			std::span<const FGpuVfxEmitterUniform>(Frames.data(), Frames.size()), true, Handles,
			KParticleCount, Pipeline.GetSortCapacity(), RunPlane);
		Expect(bRan, "W2B.3: the plane-collision scene ran");

		float Lowest      = std::numeric_limits<float>::max();
		float Highest     = std::numeric_limits<float>::lowest();
		bool  bFinite     = true;
		std::uint32_t OnFloor = 0u;
		for (const FGpuVfxParticle& Particle : RunPlane.Particles)
		{
			Lowest  = (std::min)(Lowest, Particle.Position.Y);
			Highest = (std::max)(Highest, Particle.Position.Y);
			bFinite = bFinite && W2BFinite(Particle.Position);
			if (Particle.Position.Y >= 0.0f)
			{
				++OnFloor;
			}
		}
		Expect(bFinite, "W2B.3: every plane-collision particle is finite");
		Expect(Lowest >= -1.0e-3f,
			"W2B.3: HARD: no particle penetrates the collision plane (surface push-out + restitution)");
		Expect(OnFloor == KParticleCount && Highest > 0.0f,
			"W2B.3: the whole pool rests on or above the plane (and the bounce really happened)");
	}

	// ── E.11: scene 3 -- SDF collision pushes the pool out of an 8 m sphere ──────────────────
	FW2BVfxRunResult RunSdf;
	{
		FGpuVfxEmitterUniform Reset = W2BMakeUniform(KParticleCount, 0x22u, FVec3{}, FVec3{}, 0.05f,
			0.0f, 0.0f, 0u, 0u,
			Maho::VfxGpuCollisionFlags(EVfxGpuCollisionFlagType::Sdf));
		// Same reason as the plane scene: nobody may die before it has been pushed out of the sphere.
		Reset.LifetimeSpeed = FVec4{ 100.0f, 200.0f, 0.0f, 1.0f };
		Reset.Shape         = FVec4{ 0.25f, 0.05f, 0.60f, 0.6f };
		const std::array<FGpuVfxEmitterUniform, 1> Frames{ Reset };
		const bool bRan = W2BRecordRun(*RHI, Pipeline, Reset,
			std::span<const FGpuVfxEmitterUniform>(Frames.data(), Frames.size()), true, Handles,
			KParticleCount, Pipeline.GetSortCapacity(), RunSdf);
		Expect(bRan, "W2B.3: the SDF-collision scene ran");

		float LowestRadius = std::numeric_limits<float>::max();
		std::uint32_t Outside = 0u;
		for (const FGpuVfxParticle& Particle : RunSdf.Particles)
		{
			const float Radius = Particle.Position.Length();
			LowestRadius = (std::min)(LowestRadius, Radius);
			if (Radius >= 7.0f)
			{
				++Outside;
			}
		}
		// A 32^3 SDF over a 32 m box has a 1 m texel, so the trilinear reconstruction of an 8 m sphere is
		// only accurate to about one texel: 6.5 m is the honest bound for "it was pushed out".
		Expect(LowestRadius >= 6.5f,
			"W2B.3: HARD: the SDF resolver pushed every particle out of the 8 m sphere");
		Expect(Outside == KParticleCount,
			"W2B.3: the whole pool is outside the sphere (the sampled gradient really steered it)");
	}

	// ── E.12: scene 4 -- depth collision keeps the pool in front of a 10 m depth wall ────────
	FW2BVfxRunResult RunDepth;
	{
		FGpuVfxEmitterUniform Reset = W2BMakeUniform(KParticleCount, 0x33u, FVec3{},
			FVec3{ 0.0f, 0.0f, 400.0f }, 0.25f, 0.0f, 0.0f, 0u, 0u,
			Maho::VfxGpuCollisionFlags(EVfxGpuCollisionFlagType::Depth));
		Reset.ViewProj          = W2BMakePerspectiveDepth(1.0472f, 1.0f, 0.1f, 1000.0f);
		Reset.CameraPosition    = FVec4{ 0.0f, 0.0f, 0.0f, 0.0f };
		Reset.CameraDirection   = FVec4{ 0.0f, 0.0f, 1.0f, 0.0f };
		Reset.Timing            = FVec4{ 0.25f, 0.0f, 0.0f, 0.0f };
		// The depth test needs the particle INSIDE the frustum: a 1.2 rad cone at 60 m/s would leave the
		// 60-degree fov before the first sample, so this scene uses a narrow, slow emission (and again a
		// long lifetime, so no slot freezes in front of the wall).
		Reset.LifetimeSpeed     = FVec4{ 100.0f, 200.0f, 0.0f, 2.0f };
		Reset.Shape             = FVec4{ 0.25f, 0.05f, 0.25f, 0.6f };

		std::array<FGpuVfxEmitterUniform, 2> Frames{ Reset, Reset };
		Frames[0].Timing = FVec4{ 0.25f, 0.25f, 0.0f, 0.0f };
		Frames[1].Timing = FVec4{ 0.25f, 0.50f, 0.0f, 0.0f };

		const bool bRan = W2BRecordRun(*RHI, Pipeline, Reset,
			std::span<const FGpuVfxEmitterUniform>(Frames.data(), Frames.size()), true, Handles,
			KParticleCount, Pipeline.GetSortCapacity(), RunDepth);
		Expect(bRan, "W2B.3: the depth-collision scene ran");

		float HighestZ  = std::numeric_limits<float>::lowest();
		std::uint32_t AtWall = 0u;
		for (const FGpuVfxParticle& Particle : RunDepth.Particles)
		{
			HighestZ = (std::max)(HighestZ, Particle.Position.Z);
			if (Particle.Position.Z >= 9.0f)
			{
				++AtWall;
			}
		}
		Expect(HighestZ <= 10.0f + 1.0e-3f,
			"W2B.3: HARD: no particle sinks behind the sampled linear-depth wall (10 m)");
		Expect(AtWall == KParticleCount,
			"W2B.3: the whole pool was pushed back onto the wall (a real resolver, not a no-op)");
	}

	// ── E.13: 0 Vulkan Validation Error / Warning across the whole GPU block ────────────────
	Expect(RHI->GetValidationErrorCount() == ValidationErrorsBefore,
		"W2B.3: the particle chain added ZERO Vulkan Validation Errors");
	Expect(RHI->GetValidationWarningCount() == ValidationWarningsBefore,
		"W2B.3: the particle chain added ZERO Vulkan Validation Warnings");
	Expect(RHI->GetValidationErrorCount() == 0u && RHI->GetValidationWarningCount() == 0u,
		"W2B.3: the whole GPU particle path is Vulkan validation clean (0 errors / 0 warnings)");
	Expect(RHI->GetBlockingUploadCount() >= BlockingUploadsBefore,
		"W2B.3: the blocking-upload counter is still well defined after the runs");

	// ── E.14: teardown (the device is left exactly as it was found) ──────────────────────────
	if (bPipelineValid)
	{
		Pipeline.Release();
	}
	W2BReleaseGpuHandles(*RHI, Handles);
	RHI->WaitIdle();
	Expect(!Pipeline.IsValid(), "W2B.3: the pipeline released every GPU object");
	Platform->DestroyWindow();
	Modules.UninstallAll();
	Expect(Maho::GetRHI() == nullptr && Maho::GetRenderService() == nullptr
			&& Maho::GetPlatform() == nullptr,
		"W2B.3: UninstallAll withdrew every service (no dangling device across the next suite)");
}

// ════════════════════════════════════════════════════════════════════════════════════════════════
// ════════════════════════════════════════════════════════════════════════════════════════════════
inline void RunWave2BGpuVfxTests()
{
	std::printf("[W2B.3] GPU particle suite starting (previous checks=%d failures=%d)\n", GChecks,
		GFailures);
	std::fflush(stdout);

	// CPU-only blocks: the GPU ABI, the ribbon arc-length parameterisation, the mesh-particle export,
	// the view sort and every sort / soft-particle contract the device run depends on.
	TestW2BVfxAbi();
	TestW2BVfxRibbonArcLength();
	TestW2BVfxMeshParticlesAndSort();
	TestW2BVfxSortAndSoftParticlesCpu();

	std::printf("[W2B.3] CPU ABI / arc-length / sort contracts done (checks=%d failures=%d)\n", GChecks,
		GFailures);
	std::fflush(stdout);

	// The real device: headless Vulkan + 65,536 particles through the whole chain, four scenes.
	TestW2BVfxDevice();

	std::printf("[W2B.3] GPU particle suite finished (checks=%d failures=%d)\n", GChecks, GFailures);
	std::fflush(stdout);
}

} // namespace MahoSandboxWave2BVfx
