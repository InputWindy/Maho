/// @file
/// @brief `Vsm.SamplingDepthSpaceContract` — the ONE depth quantity a virtual shadow map has, graded on both
///        sides of the physical pool against the mechanism's own CPU reference (`VirtualShadowMap/VsmMath.h`),
///        with no device at all.
///
/// WHY THIS CASE EXISTS. A VSM can be healthy in every other respect — pages marked, allocated, rasterised
/// and sampled — and still light the whole world, because the value the raster WRITES and the value the
/// sampler COMPARES live in different depth spaces. That is not a subtle artefact: `Sample.Depth >
/// ShadowUvz.z` simply never becomes true, the hard path and SMRT both answer `1.0`, and the frame looks
/// like "the mechanism is not wired up" while 27 360 caster draws per frame prove it is.
///
/// The chain `VsmMath.h` §1b states, and this file grades end to end:
///
///   light-view z --`VsmMakeReverseZOrtho`--> clip z in [0, 1]   (Vulkan / UE, NOT a GL `[-1, 1]`)
///   clip z       --`VsmMakeUvScaleBias`----> uv z == clip z      (the `z` row is the identity)
///   clip z       --viewport depth range---> `gl_FragCoord.z`    ([0, 1] => the identity)
///
/// so `gl_FragCoord.z` (written into the pool) and `ShadowUvz.z` (computed from `WorldToShadowUV`) are the
/// SAME number. The three clauses the execution order demands are graded in that order:
///
///   1. **occlusion agreement** — a caster between the light and the receiver is judged occluding by the
///      sampler's own inequality, using depths produced by the write path and the read path;
///   2. **no self-shadow** — a receiver compared against its OWN depth is lit, with the shipped bias and with
///      `0`;
///   3. **the ends of the range** — `ZNear` maps to `1.0` and `ZFar` to `0.0` in BOTH spaces.
///
/// A fourth clause locks the failure mode this round was opened for (`VsmMath.h` §3c-2): a page's depth lives
/// in TWO storages, and a per-page init that resets only one of them leaves the page reading "far" — fully
/// lit — from the second frame onward.
#include "TestFramework.h"

#include <VirtualShadowMap/VsmMath.h>
#include <VirtualShadowMap/VsmTypes.h>

#include <array>
#include <cmath>
#include <cstdint>
#include <string>

namespace
{

using Maho::FVsmClipmapLevel;
using Maho::FVsmMat4D;
using Maho::FVsmRasterPageDepthField;
using Maho::FVec3;
using Maho::FVec4;
using Maho::FMat4;
using Maho::KVsmPageInitDepth;
using Maho::KVsmRasterViewportMaxDepth;
using Maho::KVsmRasterViewportMinDepth;

/// @brief The fixture: ONE real clipmap level plus the exact `WorldToShadowUV` the module uploads.
///
/// Everything here is the shipped construction, not a hand-made table: `VsmBuildClipmapLevel` owns the page
/// grid, the whole-page snapping and the Reverse-Z depth range, and `WorldToClip` is post-multiplied by the
/// light view exactly as `VsmBuildDirectionalClipmap` does. `WorldToShadowUV` is then
/// `VsmMakeUvScaleBias() * WorldToClip`, which is the composition `AppendClipmapProjections` uploads — so a
/// test that disagreed with the renderer would have to disagree with `VsmMakeUvScaleBias` itself.
struct FDepthSpaceFixture
{
	FVsmClipmapLevel Level;
	FVsmMat4D WorldToLightView;
	FMat4 WorldToShadowUv;
	double ZNear = 0.0;
	double ZFar = 1.0;

	/// @brief The inverse of the light view: `world_i = sum_k light_k * At(i, k)`.
	///
	/// This is `VsmMath.h`'s own inverse (the expression `VsmBuildDirectionalClipmap` uses for `WorldCenter*`),
	/// so a probe built here is a real world point, not a re-derivation of the projection.
	[[nodiscard]] FVec3 WorldFromLightView(double LightX, double LightY, double LightZ) const noexcept
	{
		const double X = (LightX * WorldToLightView.At(0, 0)) + (LightY * WorldToLightView.At(0, 1))
			+ (LightZ * WorldToLightView.At(0, 2));
		const double Y = (LightX * WorldToLightView.At(1, 0)) + (LightY * WorldToLightView.At(1, 1))
			+ (LightZ * WorldToLightView.At(1, 2));
		const double Z = (LightX * WorldToLightView.At(2, 0)) + (LightY * WorldToLightView.At(2, 1))
			+ (LightZ * WorldToLightView.At(2, 2));
		return FVec3{ static_cast<float>(X), static_cast<float>(Y), static_cast<float>(Z) };
	}

	/// @brief The READ side: what the sampler computes as `ShadowUvz.z` (`VsmProjectToLevelUv`'s `z`).
	[[nodiscard]] bool ReadDepth(const FVec3& World, double& OutZ) const noexcept
	{
		std::array<double, 4> Uv{};
		if (!Maho::VsmProjectToLevelUv(Level, WorldToLightView, static_cast<double>(World.X),
				static_cast<double>(World.Y), static_cast<double>(World.Z), Uv))
		{
			return false;
		}
		OutZ = Uv[2];
		return true;
	}

	/// @brief The WRITE side: `gl_FragCoord.z` as the page-raster fragment stage would store it.
	///
	/// This goes through the UPLOADED matrix (a different code path from `ReadDepth`), divides by `w` like the
	/// vertex stage's perspective divide, and then applies the rasteriser's viewport depth transform.
	[[nodiscard]] bool WriteDepth(const FVec3& World, double& OutDeviceZ) const noexcept
	{
		const FVec4 Clip = WorldToShadowUv * FVec4{ World.X, World.Y, World.Z, 1.0f };
		if (!(Clip.W > 1.0e-9f))
		{
			return false;
		}
		OutDeviceZ = static_cast<double>(Maho::VsmRasterDeviceDepthFromNdc(Clip.Z / Clip.W));
		return true;
	}
};

/// @brief Builds the fixture around a synthetic level: 64 m radius, `ZRangeScale == 1`.
[[nodiscard]] FDepthSpaceFixture MakeFixture()
{
	FDepthSpaceFixture Fixture;
	constexpr double NearLevelRadius = 64.0;
	// A light that travels straight down: light view `+Z` is the direction the light travels, so a receiver's
	// light-view `z` IS its height above the level centre — which makes "a caster between the light and the
	// receiver" a plain addition instead of a geometry puzzle.
	const FVec3 LightDirection{ 0.0f, -1.0f, 0.0f };
	Fixture.WorldToLightView = Maho::VsmMakeLightViewMatrix(LightDirection);

	// An off-grid view centre on purpose: the whole-page snapping must not be what makes the arithmetic line
	// up, and the depth window is centred on it.
	Fixture.Level = Maho::VsmBuildClipmapLevel(0u, 3.25, 1.5, -7.75, NearLevelRadius, 0u, 1.0, 0, 0, nullptr);
	// `VsmBuildClipmapLevel` returns light-view -> clip (it deliberately does not know the light view).
	Fixture.Level.WorldToClip = Fixture.Level.WorldToClip * Fixture.WorldToLightView;
	Fixture.Level.WorldToClipFloat = Fixture.Level.WorldToClip.ToFloat();
	Fixture.WorldToShadowUv = Maho::VsmMakeUvScaleBias() * Fixture.Level.WorldToClipFloat;

	// The level's own depth window: `ViewRadiusZ = LevelRadius * ZRangeScale` around the level centre
	// (`VsmBuildClipmapLevel`), read back from the `ZScale` / `ZOffset` it produced rather than re-derived.
	const double ViewRadiusZ = (std::fabs(Fixture.Level.ZScale) > 1.0e-30)
		? (1.0 / std::fabs(Fixture.Level.ZScale)) : 2.0;
	Fixture.ZNear = Fixture.Level.CenterZ - (0.5 * ViewRadiusZ);
	Fixture.ZFar = Fixture.Level.CenterZ + (0.5 * ViewRadiusZ);
	return Fixture;
}

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// Clause 1 + 3 — the write space IS the read space, including at both ends of the range
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief Grades that `gl_FragCoord.z` and `ShadowUvz.z` are the same number, and that the ends map to 1/0.
void CheckOneDepthSpace(Maho::Test::FCaseContext& Context)
{
	const FDepthSpaceFixture Fixture = MakeFixture();
	MAHO_TEST_REQUIRE_MSG(Context, Fixture.Level.HalfLevelDim > 0.0,
		"the shipped clipmap-level builder must produce a usable level");
	MAHO_TEST_REQUIRE_MSG(Context, Fixture.ZFar > Fixture.ZNear,
		"the level's depth window must be non-degenerate");

	// ── 1. The projection's `z` row really is Vulkan `[0, 1]` Reverse-Z, at BOTH ends ─────────────
	//
	// `ZNear -> 1`, `ZFar -> 0`, evaluated on the level's OWN `ZScale` / `ZOffset` — the coefficients the
	// matrix and `VsmProjectToLevelUv` are both built from. A GL-style `[-1, 1]` ortho would put the near end
	// at `-1`, and then the write side (`[0, 1]` device depth) and the read side (`[-1, 1]` clip `z`) would
	// differ by `z * 0.5 + 0.5` — the exact divergence this case exists to catch.
	{
		const double AtNear = (Fixture.Level.ZScale * Fixture.ZNear) + Fixture.Level.ZOffset;
		const double AtFar = (Fixture.Level.ZScale * Fixture.ZFar) + Fixture.Level.ZOffset;
		MAHO_TEST_CHECK_MSG(Context, std::abs(AtNear - 1.0) < 1.0e-9,
			"`z_view == ZNear` must be clip `z == 1`, got " + std::to_string(AtNear));
		MAHO_TEST_CHECK_MSG(Context, std::abs(AtFar) < 1.0e-9,
			"`z_view == ZFar` must be clip `z == 0`, got " + std::to_string(AtFar));
	}

	// ── 2. Round-trip probes through BOTH real code paths ─────────────────────────────────────────
	//
	// `LightX/Y` are the level centre's, so every probe's uv sits at `(0.5, 0.5)` and only `z` moves — which
	// keeps this clause about the DEPTH space and nothing else. The two ends are probed just INSIDE the
	// window: a probe exactly on the boundary would be decided by the float round-trip through the world
	// position, and a contract test must not be flaky at its own endpoints (the exact ends are asserted above).
	const double Range = Fixture.ZFar - Fixture.ZNear;
	const double Inset = 1.0e-5 * Range;
	struct FProbe
	{
		const char* Name;
		double LightZ;
		double ExpectedZ;
	};
	const FProbe Probes[3] = {
		{ "ZNear", Fixture.ZNear + Inset, 1.0 - 1.0e-5 },
		{ "ZFar", Fixture.ZFar - Inset, 1.0e-5 },
		{ "mid-range receiver", Fixture.ZNear + (0.25 * Range), 0.75 },
	};

	for (const FProbe& Probe : Probes)
	{
		const FVec3 World = Fixture.WorldFromLightView(Fixture.Level.CenterX, Fixture.Level.CenterY,
			Probe.LightZ);
		double ReadZ = -1.0;
		double WriteZ = -1.0;
		MAHO_TEST_REQUIRE_MSG(Context, Fixture.ReadDepth(World, ReadZ),
			std::string(Probe.Name) + " must be inside the level's uv/depth window on the read side");
		MAHO_TEST_REQUIRE_MSG(Context, Fixture.WriteDepth(World, WriteZ),
			std::string(Probe.Name) + " must be in front of the projection on the write side");

		// (a) The two ends of the range, in BOTH spaces.
		MAHO_TEST_CHECK_MSG(Context, std::abs(ReadZ - Probe.ExpectedZ) < 1.0e-5,
			std::string(Probe.Name) + ": the sampler's reference depth must be "
				+ std::to_string(Probe.ExpectedZ) + ", got " + std::to_string(ReadZ));
		MAHO_TEST_CHECK_MSG(Context, std::abs(WriteZ - Probe.ExpectedZ) < 1.0e-5,
			std::string(Probe.Name) + ": the written device depth must be " + std::to_string(Probe.ExpectedZ)
				+ ", got " + std::to_string(WriteZ));

		// (b) …and they are the SAME number, which is the clause that makes the compare meaningful.
		MAHO_TEST_CHECK_MSG(Context, std::abs(ReadZ - WriteZ) < 1.0e-6,
			std::string(Probe.Name) + ": `gl_FragCoord.z` (" + std::to_string(WriteZ)
				+ ") and `ShadowUvz.z` (" + std::to_string(ReadZ) + ") must be the same depth space");
	}

	// ── 3. The negative control: a GL-style remap on EITHER side breaks the identity ──────────────
	//
	// This asserts that the WRONG formula differs, on purpose. Without it the clause above could pass on
	// `0 == 0` at one end and the test would be blind exactly where the historical bug was.
	{
		const double MidZ = 0.25; // a legitimate mid-range reference depth (Reverse-Z, near == 1)
		const double GlRemap = (MidZ * 0.5) + 0.5;
		MAHO_TEST_CHECK_MSG(Context, std::abs(GlRemap - MidZ) > 1.0e-3,
			"the GL `[-1, 1]` remap must NOT be the identity: a `* 0.5 + 0.5` on either side is a real "
			"divergence, not a rounding detail");
		MAHO_TEST_CHECK(Context, std::fabs(Maho::VsmRasterDeviceDepthFromNdc(static_cast<float>(MidZ))
			- static_cast<float>(MidZ)) < 1.0e-7f);
	}

	// ── 3b. `w == 1`, so the perspective divide is not secretly scaling the depth ──────────────────
	//
	// An orthographic clip `w` is 1 by construction (`VsmMakeReverseZOrtho`'s bottom row is the identity and
	// `VsmMakeUvScaleBias`'s is too), which is what lets the vertex stage's divide be a no-op for this pass.
	// A `w != 1` from a mis-ordered matrix product would rescale `x`, `y` AND `z` together and look like a
	// projection bug rather than a depth-space bug.
	{
		const FVec3 World = Fixture.WorldFromLightView(Fixture.Level.CenterX, Fixture.Level.CenterY,
			Fixture.ZNear + (0.5 * Range));
		const FVec4 Clip = Fixture.WorldToShadowUv * FVec4{ World.X, World.Y, World.Z, 1.0f };
		MAHO_TEST_CHECK_MSG(Context, std::fabs(Clip.W - 1.0f) < 1.0e-6f,
			"an orthographic projection record must have `w == 1`, got " + std::to_string(Clip.W));
	}

	// ── 4. Monotonicity: NEARER to the light is a LARGER stored value (why the compare is `>`) ────
	{
		double Previous = 2.0;
		bool bMonotonic = true;
		for (int Index = 0; Index < 8; ++Index)
		{
			const FVec3 World = Fixture.WorldFromLightView(Fixture.Level.CenterX, Fixture.Level.CenterY,
				Fixture.ZNear + ((0.125 * Range) * static_cast<double>(Index)));
			double WriteZ = -1.0;
			if (!Fixture.WriteDepth(World, WriteZ) || !(WriteZ < Previous))
			{
				bMonotonic = false;
				break;
			}
			Previous = WriteZ;
		}
		MAHO_TEST_CHECK_MSG(Context, bMonotonic,
			"walking the probe AWAY from the light must decrease the stored depth (Reverse-Z)");
	}
}

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// Clause 2 — the sampler's inequality, on depths both paths produced
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief Grades the occlusion decision, the self-shadow floor and the SIGN of the bias.
void CheckOcclusionDecision(Maho::Test::FCaseContext& Context)
{
	const FDepthSpaceFixture Fixture = MakeFixture();
	const float Bias = Maho::FVsmConfig{}.DepthBias;
	MAHO_TEST_REQUIRE_MSG(Context, Bias > 0.0f, "the shipped depth bias must be a positive Reverse-Z lift");

	// A receiver 1.5 m into the level's depth window and a caster 6 m UP TOWARD the light from it. Light-view
	// `+Z` is the direction the light TRAVELS (`VsmMakeLightViewMatrix`), so "nearer the light" is a SMALLER
	// light-view `z` — getting this sign wrong is how a test ends up grading the wrong side of the light.
	const double ReceiverLightZ = 1.5;
	const double CasterLightZ = ReceiverLightZ - 6.0;
	const FVec3 Receiver = Fixture.WorldFromLightView(Fixture.Level.CenterX, Fixture.Level.CenterY,
		ReceiverLightZ);
	const FVec3 Caster = Fixture.WorldFromLightView(Fixture.Level.CenterX, Fixture.Level.CenterY,
		CasterLightZ);

	double ReceiverReadZ = -1.0;
	double ReceiverWriteZ = -1.0;
	double CasterWriteZ = -1.0;
	MAHO_TEST_REQUIRE(Context, Fixture.ReadDepth(Receiver, ReceiverReadZ));
	MAHO_TEST_REQUIRE(Context, Fixture.WriteDepth(Receiver, ReceiverWriteZ));
	MAHO_TEST_REQUIRE(Context, Fixture.WriteDepth(Caster, CasterWriteZ));

	// (a) OCCLUSION AGREES. The stored depth comes from the WRITE path, the reference from the READ path, and
	//     the sampler's own inequality (`KVsmSamplingBodyGlsl.glsl:252-253`) must call it shadowed. The swapped
	//     pair is checked too, so the case cannot pass by "everything is shadowed".
	MAHO_TEST_CHECK_MSG(Context,
		Maho::VsmSampleShadowSingleTapReference(static_cast<float>(CasterWriteZ),
			static_cast<float>(ReceiverReadZ), Bias) == 0.0f,
		"a caster at " + std::to_string(CasterWriteZ) + " between the light and the receiver at "
			+ std::to_string(ReceiverReadZ) + " must be judged OCCLUDING");
	MAHO_TEST_CHECK_MSG(Context,
		Maho::VsmSampleShadowSingleTapReference(static_cast<float>(ReceiverReadZ),
			static_cast<float>(CasterWriteZ), Bias) == 1.0f,
		"the same pair with the roles swapped must be LIT: the comparison is directional, not symmetric");

	// (b) The caster's stored depth is the one a page would hold, and it is NEARER to the light (larger).
	MAHO_TEST_CHECK(Context, CasterWriteZ > ReceiverReadZ);

	// (c) NO SELF-SHADOW: a receiver compared against its own depth is lit — with the shipped bias and with
	//     `0`. This is the bias floor: a compare that shadowed here would blacken every lit surface.
	MAHO_TEST_CHECK_MSG(Context,
		Maho::VsmSampleShadowSingleTapReference(static_cast<float>(ReceiverWriteZ),
			static_cast<float>(ReceiverReadZ), Bias) == 1.0f,
		"a receiver must never shadow itself with the shipped bias");
	MAHO_TEST_CHECK_MSG(Context,
		Maho::VsmSampleShadowSingleTapReference(static_cast<float>(ReceiverWriteZ),
			static_cast<float>(ReceiverReadZ), 0.0f) == 1.0f,
		"a receiver must not shadow itself even with a zero bias (the compare is strict `>`)");

	// (d) The bias is a LIFT toward the light: an occluder inside the bias window is not yet an occluder, and
	//     one just outside it is. A sign error here is invisible in a lit frame and very visible in a dark one.
	const float Reference = static_cast<float>(ReceiverReadZ);
	MAHO_TEST_CHECK(Context,
		Maho::VsmSampleShadowSingleTapReference(Reference + (0.5f * Bias), Reference, Bias) == 1.0f);
	MAHO_TEST_CHECK(Context,
		Maho::VsmSampleShadowSingleTapReference(Reference + (2.0f * Bias), Reference, Bias) == 0.0f);
}

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// Clause 4 — the page's depth field must survive a re-render (the two-storage invariant)
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief Grades `FVsmRasterPageDepthField` against the two ways a page can be written.
void CheckPageDepthFieldSurvivesRedraw(Maho::Test::FCaseContext& Context)
{
	// The pool's far plane and the rasteriser's minimum depth are the same number under Reverse-Z: a change to
	// the viewport range that forgot the pool would break every cached page silently. These three are
	// compile-time facts of the mechanism, so they are asserted where they can never be skipped.
	static_assert(KVsmPageInitDepth == KVsmRasterViewportMinDepth,
		"the page-init depth (the far plane) must equal the page raster's minimum viewport depth");
	static_assert(Maho::VsmRasterDeviceDepthFromNdc(0.0f) == KVsmPageInitDepth,
		"a clip `z` of 0 must be the page-init depth (Reverse-Z far)");
	static_assert(KVsmRasterViewportMaxDepth == 1.0f,
		"the page raster's viewport depth range must be [0, 1] for `gl_FragCoord.z` to equal clip `z`");

	// A caster well in front of the far plane. A page being re-rendered starts from the far plane by
	// construction (`RecordPageInitDraws` runs before its casters), which is what makes this hermetic.
	const float CasterDepth = 0.375f;
	const float ReferenceDepth = 0.25f;

	// ── (a) The SHIPPED sequence: init, rasterise, init, rasterise (two frames of the same page) ────
	{
		FVsmRasterPageDepthField Field;
		Field.Init();
		MAHO_TEST_CHECK_MSG(Context, Field.Rasterize(CasterDepth),
			"a caster in front of a freshly initialised page must pass the depth test");
		MAHO_TEST_CHECK(Context, Field.PoolDepth == CasterDepth);
		const float FirstFrame = Field.PoolDepth;

		Field.Init();
		MAHO_TEST_CHECK_MSG(Context, Field.Rasterize(CasterDepth),
			"the SAME caster must still pass on the next frame: the init reset the depth attachment too");
		MAHO_TEST_CHECK_MSG(Context, Field.PoolDepth == FirstFrame,
			"a re-rendered page must end up with the depth it had in frame 1, not with the far plane");
		MAHO_TEST_CHECK(Context,
			Maho::VsmSampleShadowSingleTapReference(Field.PoolDepth, ReferenceDepth, 0.0f) == 0.0f);
	}

	// ── (b) The FORBIDDEN sequence: an init that resets only the pool ───────────────────────────────
	//
	// Vulkan cannot depth-write without a depth test ("Depth writes are always disabled when
	// `depthTestEnable` is `VK_FALSE`"), so a `bDepthTest = false` init pass writes the colour and leaves the
	// attachment holding frame 1's nearest occluder. The assertion below is what makes that unreintroducible.
	{
		FVsmRasterPageDepthField Field;
		Field.Init();
		MAHO_TEST_REQUIRE(Context, Field.Rasterize(CasterDepth));

		// The partial init: the colour goes back to the far plane, the depth attachment keeps frame 1's value.
		Field.PoolDepth = KVsmPageInitDepth;
		MAHO_TEST_CHECK_MSG(Context, !Field.Rasterize(CasterDepth),
			"with the depth attachment stale, the same caster must FAIL `Greater` -- this is the defect, and "
			"the assertion is what makes it impossible to reintroduce");
		MAHO_TEST_CHECK_MSG(Context, Field.PoolDepth == KVsmPageInitDepth, "the page then reads the FAR plane");
		MAHO_TEST_CHECK_MSG(Context,
			Maho::VsmSampleShadowSingleTapReference(Field.PoolDepth, ReferenceDepth, 0.0f) == 1.0f,
			"…so every receiver on that page is fully LIT, with the page chain and the draw list still correct");
	}
}

/// @brief `Vsm.SamplingDepthSpaceContract` — the write/read depth contract and the redraw invariant.
void VsmSamplingDepthSpaceContract(Maho::Test::FCaseContext& Context)
{
	CheckOneDepthSpace(Context);
	CheckOcclusionDecision(Context);
	CheckPageDepthFieldSurvivesRedraw(Context);
}

} // namespace

MAHO_TEST_CASE("Vsm.SamplingDepthSpaceContract", VsmSamplingDepthSpaceContract)
