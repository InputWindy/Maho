/// @file
/// VIRTUAL SHADOW MAP translation unit of the `SceneRenderer` plugin.
///
/// It owns the producer half of the handoff `GPUDriven`'s `GD_VIRTUAL_SHADOW_MAP` variant consumes: the
/// 17-level directional clipmap and the per-light projections (`UpdateVirtualShadowMapState`), the receiver
/// samples and the caster lists -- REAL resident meshes with the flattened-box list as the analytic
/// fallback -- (`BuildVirtualShadowMapScene`), the publication (`PublishVirtualShadowMap`) and the ONE frame
/// pass that runs the GPU page chain and the physical page raster (`RecordVirtualShadowMapPass`).
///
/// The anonymous namespace at the top holds the VSM budgets, the light-ranking helpers and the mesh-binding
/// resolution: they serve ONLY this TU.
#include "SceneRendererInternal.h"

using namespace Maho::SceneRendererInternal;

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// Wave 2A / S1..S7 + Gap #4: the virtual-shadow-map channel
// ══════════════════════════════════════════════════════════════════════════════════════════════════

namespace
{

/// @brief How many REAL mesh casters one frame's page raster may consume (Gap #4 / 4.2).
///
/// THE GATE THIS REPLACES, and why it is a budget instead of a scene-size limit. The prototype this gap
/// removed could only rasterise SIXTEEN world AABB boxes, so it had to give the sun shadow back to the
/// four full-geometry `2048 x 2048` cascades on any world bigger than 128 primitives -- which is exactly
/// the converted level this engine exists to render (11 002 instances). The real-geometry page raster
/// (`IVirtualShadowMapService::RecordMeshPhysicalPageRaster`) draws the caller's OWN meshes with per-page
/// AABB culling, so the level really runs on the VSM; the only thing still needed is a bound on how many
/// casters are handed to it. Round 5 / U2 raised that bound to `8 192`: the whole opaque occluding set of a
/// converted factory level, because the per-page cull makes a large list cheap (a page no caster touches
/// costs zero draws) while a truncated list is a real hole in the sun shadow. The BIGGEST-FIRST truncation
/// below therefore only ever drops props that occlude nothing the frame marks, and the mechanism still
/// reports anything it could not fit (`FVsmMeshRasterStats::PagesOverBudget`), so an even larger world is
/// observable instead of silently unshadowed.
inline constexpr std::uint32_t KVsmMeshCasterBudget = 8192u;

/// @brief How many receiver samples the CPU page-marking reference consumes per frame.
///
/// A receiver is what turns "this piece of the level is visible" into "these virtual pages must be rendered
/// this frame", so the budget is a POOL-SIZED number on purpose: every receiver above the pool's own page
/// count evicts a page that then has to be rasterised again -- and, worse, a page that could not be made
/// resident in the frame answers "lit", so the sun's contribution STEPS frame to frame. 1 024 samples at
/// six points per primitive covers the ~170 nearest primitives -- the ones a first-person camera can
/// actually see -- and the ground lattice below covers the floor they stand on.
///
/// ONE receiver marks one page PER clipmap level it falls in, so the page side of this budget is several
/// times the sample count: the factory level (`--test-factory-character`) measures 1 240 unique pages per
/// frame (`FVsmStats::RenderedPages`), which is why `KVsmPhysicalPoolPages` below is sized from that number
/// and not from this one.
inline constexpr std::uint32_t KVsmReceiverSampleBudget = 1024u;

/// @brief Receiver samples ONE primitive contributes (its AABB's top centre, centre and four sides).
inline constexpr std::uint32_t KVsmReceiversPerPrimitive = 6u;

/// @brief How many primitives the ANALYTIC BOX FALLBACK may flatten (a host with no resident meshes).
///
/// The fallback is the pre-Gap-#4 behaviour and is only reached when `Render->GetMeshGeometry` cannot serve
/// a single primitive (a cook that dropped every CPU/GPU mesh, a fixture with a stub renderer). 512 boxes is
/// 18 432 vertices -- still one upload, still one draw per page.
inline constexpr std::uint32_t KVsmFallbackBoxBudget = 512u;

/// @brief The ground receiver lattice edge (a `N x N` grid around the camera, in the XZ plane).
inline constexpr std::uint32_t KVsmGroundLatticeEdge = 12u;

/// @brief The ground receiver patch's half extent in metres (the floor a first-person camera stands on).
inline constexpr float KVsmGroundPatchRadius = 40.0f;

/// @brief The clipmap's first level radius in metres.
///
/// `LevelWorldSpan == 4 * NearLevelRadius * 2^(Level - FirstLevel)`, so `64` puts the first level's span at
/// 256 m and ONE PAGE at 2 m: a default-game scene a handful of metres across then resolves into a few dozen
/// pages instead of the thousands a 4 m radius (0.125 m pages) would ask a 256-page pool for. The far end of
/// the ladder still reaches `256 m * 2^16`, i.e. no 400 m CSM truncation.
inline constexpr float KVsmNearLevelRadius = 64.0f;

/// @brief The physical pool size (`2 048` pages == a `46 x 46` page grid, `5 888^2` texels of `R32_UInt`
///        depth + the same extent of `D32_SFloat`).
///
/// It is what holds the 17-level sun clipmap AND the local shadow lights the frame's budget allows. THE
/// SIZING RULE IS MEASURED, NOT ASSUMED: a page that cannot be made resident in a frame answers "lit"
/// (`SceneLightingAndViews.cpp`'s missing-page rule), so a pool smaller than the frame's page working set
/// turns a static camera into a sun-shadow flicker -- and the frame's own luma steps with it.
///
/// `1 024` was the pre-Round-5 value and it failed exactly that way on the factory level: 1 240 pages were
/// rasterised per frame into 1 024 slots, ~216 could not be resident, and the A/B control pair read
/// `55.767 -> 63.664` luma (+14%, 46.8% of the background changing) on a STATIC frame pair
/// (`--test-factory-character`, `albedo` view flat / `direct` view `26.0 <-> 32.0`, exposure locked at
/// `1.000`). `2 048` is the value `MAHO_ROUND5_VSM_SINGLE_TRACK_AND_GTAO_PLAN.md` already specified when
/// the local shadow-light budget doubled to 16, and with it the same run holds `55.28 <-> 55.34` luma over
/// 12 consecutive static frames.
///
/// `--test-factory-character` asserts the invariant (`RenderedPages <= PhysicalPoolPages`), so a level that
/// outgrows this pool reports the two numbers instead of silently flickering.
inline constexpr std::uint32_t KVsmPhysicalPoolPages = 2048u;

/// @brief The local shadow-light budget: the SIXTEEN most VISIBLE casting lamps of the frame.
///
/// "Most visible" is UE's own ranking, not distance. `ScreenRadius`
/// (`Engine/Source/Runtime/Engine/Private/LocalLightSceneProxy.cpp:92-99`,
/// `Engine/Source/Runtime/Engine/Private/Components/SpotLightComponent.cpp:147-165`) shrinks a lamp that is
/// behind the camera or far away, and the frustum test prefers the lamps whose influence sphere the frame
/// can actually see -- which is what keeps half the budget off the lamps behind the player.
///
/// @note The consumer's projection table is the hard ceiling (`KGPUDrivenVsmMaxProjections`): the selection
///       stops before a lamp whose six faces would not fit, so this budget is reached the moment that table
///       is sized `17 + 16 * 6`. Nothing here silently overflows it.
inline constexpr std::uint32_t KVsmLocalShadowLightBudget = 16u;

/// @brief World-space metres per metre of distance of one pixel (`2 * tan(fovY/2) / viewportHeight`).
[[nodiscard]] float VsmPixelWorldScale(const Maho::FRenderCamera& Camera,
	const Maho::FRHIExtent2D Extent) noexcept
{
	const float Height = (Extent.Height > 0u) ? static_cast<float>(Extent.Height) : 1080.0f;
	const float Tan    = std::tan(0.5f * (std::max)(Camera.FovYRadians, 1.0e-3f));
	return (2.0f * Tan) / Height;
}

/// @brief `true` when a light's bounding sphere intersects the view frustum.
///
/// The plane convention is the one `ExtractFrustumPlanes` publishes (`{xyz} = unit inward normal`,
/// `w = d`, "inside" == `dot(n, p) + d >= 0`), so this is UE's `FrustumIntersect` sphere test
/// (`Engine/Source/Runtime/Renderer/Private/SceneVisibility.cpp`'s `FrustumIntersect` family): a sphere is
/// rejected only when it lies ENTIRELY outside ONE half space. That is the conservative direction on
/// purpose -- a lamp that merely straddles a plane stays eligible, because its shadow can still enter
/// the frame.
[[nodiscard]] bool VsmLocalLightTouchesFrustum(
	const Maho::FVec4 (&Planes)[Maho::KGPUDrivenFrustumPlaneCount], const Maho::FVec3& Position,
	float Radius) noexcept
{
	for (const Maho::FVec4& Plane : Planes)
	{
		const float Distance =
			Plane.X * Position.X + Plane.Y * Position.Y + Plane.Z * Position.Z + Plane.W;
		if (Distance < -Radius)
		{
			return false;
		}
	}
	return true;
}

/// @brief UE's per-light SCREEN radius: how many pixels the light's influence covers.
///
/// Point / rect light (`Engine/Source/Runtime/Engine/Private/LocalLightSceneProxy.cpp:92-99`):
///
///     ScreenScale  = max(Viewport.X * 0.5 * ProjScale.X, Viewport.Y * 0.5 * ProjScale.Y)
///     ScreenRadius = ScreenScale * LightRadius / max(LightDistance, 1)
///
/// `LightDistance` is the distance from the view origin to the LIGHT, not to a projected screen position;
/// UE's own comment there ("We do not use projected screen position since it causes problems when the
/// light is behind the camera", `:101-109`) is precisely the property the old "first N in publish order"
/// selection lacked -- a lamp behind the player ranks as small instead of consuming a slot.
///
/// A SPOT light (`Engine/Source/Runtime/Engine/Private/Components/SpotLightComponent.cpp:147-165`) uses
/// the sphere INSCRIBED in its cone instead of the light's bounding sphere, because the bounding sphere
/// over-estimates a narrow cone:
///
///     InscribedSphereCentre = Origin + Direction * Radius * cosOuter
///     InscribedSphereRadius = Radius * sinOuter
///     ScreenRadius          = ScreenScale * InscribedSphereRadius / max(Distance, 1)
[[nodiscard]] float VsmLocalLightScreenRadius(const Maho::FRenderCamera& Camera,
	const Maho::FRHIExtent2D Extent, const Maho::FRenderSceneLight& Light) noexcept
{
	const float Aspect = (Extent.Height == 0u)
		? 1.0f
		: static_cast<float>(Extent.Width) / static_cast<float>(Extent.Height);
	// The same perspective the frame rasterises through, so `ProjScale` is the live lens and not a constant:
	// `M[0][0]` / `M[1][1]` are `1 / (aspect * tan(fovY / 2))` and `1 / tan(fovY / 2)`.
	const Maho::FMat4 Projection =
		Maho::FMat4::Perspective(Camera.FovYRadians, Aspect, Camera.NearZ, Camera.FarZ);
	const float ScreenScale = (std::max)(
		static_cast<float>(Extent.Width) * 0.5f * std::abs(Projection.At(0, 0)),
		static_cast<float>(Extent.Height) * 0.5f * std::abs(Projection.At(1, 1)));

	Maho::FVec3 Centre = Light.Position;
	float       Radius = (Light.Radius > 0.0f) ? Light.Radius : 0.0f;
	if (Light.Type == 1u)
	{
		const float CosOuter = (std::min)((std::max)(Light.CosOuterCone, -1.0f), 1.0f);
		const float SinOuter = std::sqrt((std::max)(0.0f, 1.0f - CosOuter * CosOuter));
		Centre = Light.Position + Light.Direction.Normalized() * (Radius * CosOuter);
		Radius = Radius * SinOuter;
	}
	const float Distance = (Centre - Camera.Position).Length();
	return ScreenScale * Radius / (std::max)(Distance, 1.0f);
}

/// @brief Appends one world-space AABB as 12 triangles (36 `vec3`) to the caster list.
void AppendVsmBoxTriangles(const Maho::FVec3& Min, const Maho::FVec3& Max, std::vector<float>& Out)
{
	const Maho::FVec3 Corners[8] = {
		{ Min.X, Min.Y, Min.Z }, { Max.X, Min.Y, Min.Z }, { Max.X, Max.Y, Min.Z },
		{ Min.X, Max.Y, Min.Z }, { Min.X, Min.Y, Max.Z }, { Max.X, Min.Y, Max.Z },
		{ Max.X, Max.Y, Max.Z }, { Min.X, Max.Y, Max.Z },
	};
	// The six quads of the box, each as two triangles. Winding does not matter: the mechanism's raster pass
	// is two-sided (`CullMode::None`), which is what a mirrored instance transform needs anyway.
	const std::uint32_t Quads[6][4] = {
		{ 0, 1, 2, 3 }, // -Z
		{ 4, 5, 6, 7 }, // +Z
		{ 0, 1, 5, 4 }, // -Y
		{ 3, 2, 6, 7 }, // +Y
		{ 0, 3, 7, 4 }, // -X
		{ 1, 2, 6, 5 }, // +X
	};
	for (const auto& Quad : Quads)
	{
		const std::uint32_t Order[6] = { Quad[0], Quad[1], Quad[2], Quad[0], Quad[2], Quad[3] };
		for (const std::uint32_t Index : Order)
		{
			Out.push_back(Corners[Index].X);
			Out.push_back(Corners[Index].Y);
			Out.push_back(Corners[Index].Z);
		}
	}
}

/// @brief The world-space radius of one primary-view pixel at `World` (UE's `RadiusWorld`).
///
/// `length(World - camera) * PixelWorldScale`, clamped to UE's own `1e-4` floor. This is byte for byte the
/// quantity the CONSUMER derives per shaded pixel (`GDVsmPixelRadiusWorld` in
/// `KFragmentShaderBodyVsm.glsl`), which is what makes page marking and sampling pick the SAME mip: the
/// page a receiver marks is then the page it looks up. Two different derivations here (say, the linear view
/// depth on one side and the euclidean distance on the other) would put the marker one mip away from the
/// sampler at every grazing angle, and a mip the marker never touched samples as "fully lit".
[[nodiscard]] float VsmReceiverPixelRadius(const Maho::FVec3& World, const Maho::FVec3& CameraOrigin,
	float PixelWorldScale) noexcept
{
	const float DeltaX = World.X - CameraOrigin.X;
	const float DeltaY = World.Y - CameraOrigin.Y;
	const float DeltaZ = World.Z - CameraOrigin.Z;
	const float Distance = std::sqrt((DeltaX * DeltaX) + (DeltaY * DeltaY) + (DeltaZ * DeltaZ));
	return (std::max)(Distance * PixelWorldScale, 1.0e-4f);
}

/// @brief Appends up to `KVsmReceiversPerPrimitive` receiver samples on one world AABB's visible faces.
///
/// A receiver sample is a WORLD POINT the page-marking reference resolves to a virtual page, so what matters
/// is that the samples sit on the SURFACES a shadow can land on -- the top (a roof, a beam, a machine's
/// lid), the centre (the interior of a hollow shell) and the four vertical faces (a wall) -- not that they
/// are dense. Six per primitive is enough for the pages they touch to become resident, and the budget lives
/// in `BuildVirtualShadowMapScene` because the COUNT is what costs.
void AppendVsmSurfaceSamples(const Maho::FVec3& Min, const Maho::FVec3& Max,
	const Maho::FVec3& CameraOrigin, float PixelWorldScale,
	std::vector<Maho::FVsmReceiverSample>& Out, std::uint32_t& InOutBudget)
{
	const Maho::FVec3 Center{ (Min.X + Max.X) * 0.5f, (Min.Y + Max.Y) * 0.5f, (Min.Z + Max.Z) * 0.5f };
	const Maho::FVec3 Samples[KVsmReceiversPerPrimitive] = {
		{ Center.X, Max.Y, Center.Z }, // the top face (the surface the sun reaches)
		{ Center.X, Center.Y, Center.Z }, // the interior / the centre of a hollow shell
		{ Min.X, Center.Y, Center.Z }, // -X wall
		{ Max.X, Center.Y, Center.Z }, // +X wall
		{ Center.X, Center.Y, Min.Z }, // -Z wall
		{ Center.X, Center.Y, Max.Z }, // +Z wall
	};
	for (const Maho::FVec3& Sample : Samples)
	{
		if (InOutBudget == 0u)
		{
			return;
		}
		Maho::FVsmReceiverSample Record;
		Record.WorldPosition    = Sample;
		Record.SceneDepth       = 1.0f;
		Record.PixelRadiusWorld = VsmReceiverPixelRadius(Sample, CameraOrigin, PixelWorldScale);
		Out.push_back(Record);
		--InOutBudget;
	}
}

/// @brief One scene primitive the VSM build RANKS before it publishes casters / receivers (Gap #4 / 4.2).
struct FVsmSceneCandidate
{
	std::uint32_t PrimitiveIndex = 0u;
	Maho::FVec3   WorldMin{ 0.0f, 0.0f, 0.0f };
	Maho::FVec3   WorldMax{ 0.0f, 0.0f, 0.0f };
	/// @brief The AABB's bounding-sphere radius in metres (the caster importance key).
	float         Radius = 0.0f;
	/// @brief Squared distance from the camera to the AABB centre (the receiver importance key).
	float         DistanceSq = 0.0f;
};

/// @brief The resident GPU geometry of one `MeshId`: its POSITION stream plus its index buffer.
///
/// This is the whole "zero duplication" claim in one struct: `PositionBuffer` is the buffer
/// `IRenderService::UploadMeshGeometry` created for the mesh the opaque pass draws -- no second copy exists.
struct FVsmMeshBinding
{
	Maho::FRHIBufferHandle PositionBuffer{};
	std::uint64_t          PositionOffset = 0u;
	Maho::FRHIBufferHandle IndexBuffer{};
	std::uint32_t          IndexCount = 0u;
	bool                   bIndex32 = true;
	/// @brief `true` once resolved -- including a NEGATIVE resolution (a mesh with no usable layout).
	bool                   bResolved = false;
};

/// @brief Resolves a `MeshId`'s resident GPU position stream + index buffer.
///
/// The engine's geometry contract (`RenderKit` uploads four SoA streams, the first a tightly packed
/// `FVec3`) is what makes this a lookup rather than a conversion: `Float3 @ 0`, stride 12. A mesh that
/// violated it is reported as unavailable instead of being drawn from mis-strided memory.
[[nodiscard]] bool ResolveVsmMeshBinding(const Maho::IRenderService& Render, std::uint32_t MeshId,
	FVsmMeshBinding& Out)
{
	const Maho::FMeshGeometry Geometry = Render.GetMeshGeometry(MeshId);
	if (!Geometry.IsValid())
	{
		return false;
	}
	const Maho::FVertexStreamElement* Position =
		Geometry.FindElement(Maho::EVertexAttributeType::Position);
	if (Position == nullptr || Position->Format != Maho::ERHIVertexFormat::Float3
		|| Position->Offset != 0u || Position->StreamIndex >= Geometry.StreamCount)
	{
		return false;
	}
	const Maho::FVertexStream& Stream = Geometry.Streams[Position->StreamIndex];
	if (!Stream.IsValid() || Stream.bPerInstance
		|| Stream.Stride != Maho::KVsmMeshCasterVertexStrideBytes)
	{
		return false;
	}
	Out.PositionBuffer = Stream.Buffer;
	Out.PositionOffset = Stream.Offset;
	Out.IndexBuffer    = Geometry.IndexBuffer;
	Out.IndexCount     = Geometry.IndexCount;
	Out.bIndex32       = Geometry.bIndex32;
	return Out.IndexCount >= 3u;
}

/// @brief One mesh id's LOCAL-space AABB (measured once per id, then reused by every instance of it).
struct FVsmLocalBounds
{
	Maho::FVec3 Min{ 0.0f, 0.0f, 0.0f };
	Maho::FVec3 Max{ 0.0f, 0.0f, 0.0f };
	bool        bValid = false;
};

/// @brief Measures a mesh id's local AABB from whichever CPU description the kit retained.
///
/// TWO sources on purpose, and the order matters: the retained `FStaticMeshAsset` is what a converted level
/// has (and what the whole-mesh draw path needs anyway), while the Cluster-LOD asset is the only CPU
/// description the BUILT-IN meshes have -- `RenderKit` cooks those straight from its generators and never
/// caches a `FStaticMeshAsset` for them. Falling through to the cluster asset is what keeps the default
/// game's 48 cubes / spheres / planes casters instead of silently losing their shadows.
[[nodiscard]] FVsmLocalBounds ResolveVsmLocalBounds(const Maho::IRenderKitService& Kit, std::uint32_t MeshId)
{
	FVsmLocalBounds Bounds{};
	const auto Measure = [&Bounds](std::span<const Maho::FVec3> Positions) noexcept
	{
		if (Positions.empty())
		{
			return false;
		}
		Bounds.Min = Positions.front();
		Bounds.Max = Bounds.Min;
		for (const Maho::FVec3& Position : Positions)
		{
			Bounds.Min.X = (std::min)(Bounds.Min.X, Position.X);
			Bounds.Min.Y = (std::min)(Bounds.Min.Y, Position.Y);
			Bounds.Min.Z = (std::min)(Bounds.Min.Z, Position.Z);
			Bounds.Max.X = (std::max)(Bounds.Max.X, Position.X);
			Bounds.Max.Y = (std::max)(Bounds.Max.Y, Position.Y);
			Bounds.Max.Z = (std::max)(Bounds.Max.Z, Position.Z);
		}
		return true;
	};

	if (const std::shared_ptr<const Maho::FStaticMeshAsset> Geometry = Kit.GetMeshCpuGeometry(MeshId))
	{
		Bounds.Min = Geometry->BoundsMin;
		Bounds.Max = Geometry->BoundsMax;
		if ((Bounds.Max.X > Bounds.Min.X) || (Bounds.Max.Y > Bounds.Min.Y)
			|| (Bounds.Max.Z > Bounds.Min.Z))
		{
			Bounds.bValid = true;
			return Bounds;
		}
		Bounds.bValid = Measure(std::span<const Maho::FVec3>(Geometry->Positions));
		if (Bounds.bValid)
		{
			return Bounds;
		}
	}
	if (const std::shared_ptr<const Maho::FNanoMeshAsset> Nano = Kit.GetMeshNanoAsset(MeshId))
	{
		Bounds.bValid = Measure(std::span<const Maho::FVec3>(Nano->Positions));
	}
	return Bounds;
}

/// @brief Resolves a primitive's WORLD AABB from its mesh's local bounds and its own model matrix.
[[nodiscard]] bool ResolveVsmWorldBounds(const Maho::FVec3& LocalMin, const Maho::FVec3& LocalMax,
	const Maho::FMat4& ObjectMatrix, Maho::FVec3& OutMin, Maho::FVec3& OutMax)
{
	if (!(LocalMax.X >= LocalMin.X) || !(LocalMax.Y >= LocalMin.Y) || !(LocalMax.Z >= LocalMin.Z))
	{
		return false;
	}
	// The eight local corners through the model matrix: an AABB in WORLD space, which is what both the
	// receiver lattice and the caster culling need (the mechanism works in world space only).
	const Maho::FVec3 Corners[8] = {
		{ LocalMin.X, LocalMin.Y, LocalMin.Z }, { LocalMax.X, LocalMin.Y, LocalMin.Z },
		{ LocalMax.X, LocalMax.Y, LocalMin.Z }, { LocalMin.X, LocalMax.Y, LocalMin.Z },
		{ LocalMin.X, LocalMin.Y, LocalMax.Z }, { LocalMax.X, LocalMin.Y, LocalMax.Z },
		{ LocalMax.X, LocalMax.Y, LocalMax.Z }, { LocalMin.X, LocalMax.Y, LocalMax.Z },
	};
	OutMin = Maho::FVec3{ 1.0e30f, 1.0e30f, 1.0e30f };
	OutMax = Maho::FVec3{ -1.0e30f, -1.0e30f, -1.0e30f };
	for (const Maho::FVec3& Corner : Corners)
	{
		const Maho::FVec4 World = ObjectMatrix * Maho::FVec4{ Corner.X, Corner.Y, Corner.Z, 1.0f };
		OutMin.X = (std::min)(OutMin.X, World.X);
		OutMin.Y = (std::min)(OutMin.Y, World.Y);
		OutMin.Z = (std::min)(OutMin.Z, World.Z);
		OutMax.X = (std::max)(OutMax.X, World.X);
		OutMax.Y = (std::max)(OutMax.Y, World.Y);
		OutMax.Z = (std::max)(OutMax.Z, World.Z);
	}
	// A zero-extent box would rasterise nothing and would reject every projection: give it a centimetre so
	// a flat plane (a decal-thin wall panel) still occludes and still samples.
	OutMax.X = (std::max)(OutMax.X, OutMin.X + 0.01f);
	OutMax.Y = (std::max)(OutMax.Y, OutMin.Y + 0.01f);
	OutMax.Z = (std::max)(OutMax.Z, OutMin.Z + 0.01f);
	return true;
}

} // namespace

void FSceneRendererModule::BuildVirtualShadowMapScene(const Maho::FRenderSceneSnapshot& Snapshot)
{
	VsmReceivers.clear();
	VsmCasterPositions.clear();
	VsmCasterVertexCount = 0u;
	VsmMeshCasters.clear();
	VsmMeshCasterTriangles = 0u;
	VsmMeshCasterCandidates = 0u;

	const Maho::IRenderKitService* const Kit = Maho::GetRenderKit();
	const Maho::IRenderService* const RenderService = Render;
	if (Kit == nullptr || RenderService == nullptr)
	{
		bVsmCastersDirty = true;
		return;
	}

	// ── 1) RANK: every primitive with real geometry becomes a candidate, with its world AABB ──────────
	//
	// One linear pass, two orderings derived from it: casters by DESCENDING radius (the biggest occluders are
	// a level's ground, walls, roof and beams -- exactly what must cast) and receivers by ASCENDING camera
	// distance (what a first-person camera can actually see). Doing the ranking once, at REBUILD time, is
	// what keeps the per-frame cost of a 11 002-instance level to the marking + raster passes.
	const Maho::FVec3 CameraOrigin = Snapshot.Camera.Position;
	// One primary-view pixel's world size at one metre of distance (`2 * tan(fovY/2) / viewportHeight`).
	// It is the SAME number `PublishVirtualShadowMap` hands the consumer as `RayTuning2.y`
	// (`VsmPixelWorldScale(Camera, Extent)`), so a receiver's marking footprint and the footprint the
	// shading pass derives for the same pixel are one quantity, not two derivations that nearly agree.
	const float VsmPixelScale = VsmPixelWorldScale(Snapshot.Camera, Kit->GetRenderExtent());
	std::vector<FVsmSceneCandidate> Candidates;
	Candidates.reserve(Snapshot.Primitives.size());
	// The LOCAL bounds of a mesh id are measured once and reused by every instance of it: an imported
	// level has a few hundred meshes behind its thousands of instances, and measuring a position stream
	// per instance would be the one O(vertices) term in an otherwise O(objects) build.
	std::map<std::uint32_t, FVsmLocalBounds> LocalBounds;
	for (std::uint32_t Index = 0u; Index < Snapshot.Primitives.size(); ++Index)
	{
		const Maho::FRenderPrimitive& Primitive = Snapshot.Primitives[Index];
		auto Found = LocalBounds.find(Primitive.MeshId);
		if (Found == LocalBounds.end())
		{
			Found = LocalBounds.emplace(Primitive.MeshId, ResolveVsmLocalBounds(*Kit, Primitive.MeshId))
						.first;
		}
		const FVsmLocalBounds& Bounds = Found->second;
		Maho::FVec3 WorldMin{ 0.0f, 0.0f, 0.0f };
		Maho::FVec3 WorldMax{ 0.0f, 0.0f, 0.0f };
		if (!Bounds.bValid
			|| !ResolveVsmWorldBounds(Bounds.Min, Bounds.Max, Primitive.ObjectMatrix, WorldMin, WorldMax))
		{
			continue;
		}
		FVsmSceneCandidate Candidate{};
		Candidate.PrimitiveIndex = Index;
		Candidate.WorldMin       = WorldMin;
		Candidate.WorldMax       = WorldMax;
		const float HalfX = (WorldMax.X - WorldMin.X) * 0.5f;
		const float HalfY = (WorldMax.Y - WorldMin.Y) * 0.5f;
		const float HalfZ = (WorldMax.Z - WorldMin.Z) * 0.5f;
		Candidate.Radius = std::sqrt(HalfX * HalfX + HalfY * HalfY + HalfZ * HalfZ);
		const float DeltaX = (WorldMin.X + WorldMax.X) * 0.5f - CameraOrigin.X;
		const float DeltaY = (WorldMin.Y + WorldMax.Y) * 0.5f - CameraOrigin.Y;
		const float DeltaZ = (WorldMin.Z + WorldMax.Z) * 0.5f - CameraOrigin.Z;
		Candidate.DistanceSq = DeltaX * DeltaX + DeltaY * DeltaY + DeltaZ * DeltaZ;
		Candidates.push_back(Candidate);
	}
	VsmMeshCasterCandidates = static_cast<std::uint32_t>(Candidates.size());

	// ── 2) CASTERS: the real meshes, biggest occluder first, inside `KVsmMeshCasterBudget` ─────────────
	//
	// The GPU position stream / index buffer of a `MeshId` is resolved ONCE per mesh id (an imported level
	// has a few hundred distinct meshes behind its thousands of instances), and a translucent or
	// non-casting instance is skipped here for the same reason the CSM skips it: a glass pane and a lamp
	// housing must not occlude the sun.
	std::vector<FVsmSceneCandidate> CasterOrder = Candidates;
	std::sort(CasterOrder.begin(), CasterOrder.end(),
		[](const FVsmSceneCandidate& Lhs, const FVsmSceneCandidate& Rhs) noexcept
		{
			if (Lhs.Radius != Rhs.Radius)
			{
				return Lhs.Radius > Rhs.Radius;
			}
			// A stable total order (the sort key is a float, so ties are broken by the primitive index) keeps
			// two runs on the same scene byte-identical, which is what the S1..S7 determinism gate expects.
			return Lhs.PrimitiveIndex < Rhs.PrimitiveIndex;
		});
	std::map<std::uint32_t, FVsmMeshBinding> MeshBindings;

	for (const FVsmSceneCandidate& Candidate : CasterOrder)
	{
		if (VsmMeshCasters.size() >= KVsmMeshCasterBudget)
		{
			break;
		}
		const Maho::FRenderPrimitive& Primitive = Snapshot.Primitives[Candidate.PrimitiveIndex];
		if (!Primitive.bCastShadow || IsTranslucentPrimitive(Primitive))
		{
			continue;
		}
		FVsmMeshBinding& Binding = MeshBindings[Primitive.MeshId];
		if (!Binding.bResolved)
		{
			Binding.bResolved = true;
			(void)ResolveVsmMeshBinding(*RenderService, Primitive.MeshId, Binding);
		}
		if (!Binding.PositionBuffer.IsValid() || !Binding.IndexBuffer.IsValid())
		{
			continue;
		}
		Maho::FVsmMeshCasterDraw Caster{};
		Caster.VertexBuffer       = Binding.PositionBuffer;
		Caster.VertexBufferOffset = Binding.PositionOffset;
		Caster.IndexBuffer        = Binding.IndexBuffer;
		Caster.IndexCount         = Binding.IndexCount;
		Caster.FirstIndex         = 0u;
		Caster.VertexOffset       = 0;
		Caster.bIndex32           = Binding.bIndex32;
		Caster.LocalToWorld       = Primitive.ObjectMatrix;
		Caster.WorldBoundsMin     = Candidate.WorldMin;
		Caster.WorldBoundsMax     = Candidate.WorldMax;
		Caster.bCastShadow        = true;
		if (!Caster.IsDrawable())
		{
			continue;
		}
		VsmMeshCasters.push_back(Caster);
		VsmMeshCasterTriangles += Binding.IndexCount / 3u;
	}

	// ── 3) RECEIVERS: the surfaces a shadow can land on, nearest to the camera first ─────────────────
	std::vector<FVsmSceneCandidate> ReceiverOrder = Candidates;
	std::sort(ReceiverOrder.begin(), ReceiverOrder.end(),
		[](const FVsmSceneCandidate& Lhs, const FVsmSceneCandidate& Rhs) noexcept
		{
			if (Lhs.DistanceSq != Rhs.DistanceSq)
			{
				return Lhs.DistanceSq < Rhs.DistanceSq;
			}
			return Lhs.PrimitiveIndex < Rhs.PrimitiveIndex;
		});
	std::uint32_t ReceiverBudget = KVsmReceiverSampleBudget;
	for (const FVsmSceneCandidate& Candidate : ReceiverOrder)
	{
		if (ReceiverBudget < KVsmReceiversPerPrimitive)
		{
			break;
		}
		AppendVsmSurfaceSamples(Candidate.WorldMin, Candidate.WorldMax, CameraOrigin, VsmPixelScale,
			VsmReceivers, ReceiverBudget);
	}

	// The GROUND receivers: the surface every shadow in the room lands on, and the one a lattice has to
	// cover because the level's own floor is a single enormous mesh whose AABB centre is far from the
	// camera. A camera-centred patch (not a scene-extent grid) is what makes the floor's pages resident for
	// the frames the camera can see them in -- and an empty scene still gets a shadow gate.
	{
		const float GroundY = ((std::min)(Snapshot.Camera.Position.Y, 0.0f));
		const float Span = KVsmGroundPatchRadius * 2.0f;
		for (std::uint32_t Z = 0; Z < KVsmGroundLatticeEdge; ++Z)
		{
			for (std::uint32_t X = 0; X < KVsmGroundLatticeEdge; ++X)
			{
				const float U = (static_cast<float>(X) + 0.5f) / static_cast<float>(KVsmGroundLatticeEdge);
				const float V = (static_cast<float>(Z) + 0.5f) / static_cast<float>(KVsmGroundLatticeEdge);
				const Maho::FVec3 Ground{ CameraOrigin.X - KVsmGroundPatchRadius + Span * U, GroundY,
					CameraOrigin.Z - KVsmGroundPatchRadius + Span * V };
				Maho::FVsmReceiverSample Record;
				Record.WorldPosition    = Ground;
				Record.SceneDepth       = 1.0f;
				Record.PixelRadiusWorld = VsmReceiverPixelRadius(Ground, CameraOrigin, VsmPixelScale);
				VsmReceivers.push_back(Record);
			}
		}
	}

	// ── 4) FALLBACK: a host with NO resident mesh geometry still needs an occluder ───────────────────
	//
	// This is the pre-Gap-#4 path, kept because it is the only thing that works when
	// `IRenderService::GetMeshGeometry` cannot serve a single primitive (a cook that dropped the mirrors).
	// It flattens the ranked AABBs into ONE world-space triangle stream, which the mechanism's ANALYTIC
	// entry point (`RecordPhysicalPageRaster`) then draws -- untouched, and still graded by every Wave-2A
	// assertion.
	if (VsmMeshCasters.empty())
	{
		for (const FVsmSceneCandidate& Candidate : CasterOrder)
		{
			if (VsmCasterPositions.size() / 36u >= KVsmFallbackBoxBudget)
			{
				break;
			}
			const Maho::FRenderPrimitive& Primitive = Snapshot.Primitives[Candidate.PrimitiveIndex];
			if (!Primitive.bCastShadow || IsTranslucentPrimitive(Primitive))
			{
				continue;
			}
			AppendVsmBoxTriangles(Candidate.WorldMin, Candidate.WorldMax, VsmCasterPositions);
		}
		if (VsmCasterPositions.size() < 36u && !LastPublishedInstances.empty())
		{
			// Nothing at all resolved from the snapshot: the LAST published instance list still carries each
			// object's exact world bounds, which is a strict superset of its geometry and therefore a valid
			// conservative caster.
			for (const Maho::FGPUDrivenInstanceDesc& Instance : LastPublishedInstances)
			{
				if (VsmCasterPositions.size() / 36u >= KVsmFallbackBoxBudget)
				{
					break;
				}
				const float              Radius = (std::max)(Instance.BoundsRadius, 0.05f);
				const Maho::FVec3        Center = Instance.BoundsCenter;
				const Maho::FVec3        Min{ Center.X - Radius, Center.Y - Radius, Center.Z - Radius };
				const Maho::FVec3        Max{ Center.X + Radius, Center.Y + Radius, Center.Z + Radius };
				AppendVsmBoxTriangles(Min, Max, VsmCasterPositions);
			}
		}
	}

	bVsmCastersDirty = true;
	bVsmSceneBuilt   = true;
}

void FSceneRendererModule::PublishVirtualShadowMap()
{
	if (Driven == nullptr)
	{
		return;
	}
	Maho::FGPUDrivenVirtualShadowMapDesc Desc;
	const Maho::IRenderKitService* const Kit = Maho::GetRenderKit();
	const bool bHdr = (Kit != nullptr) && Kit->IsHdrPipelineEnabled();
	if (VirtualShadowMap == nullptr || !VirtualShadowMap->IsInitialized() || !bVsmEffectiveEnabled
		|| !bHdr)
	{
		// A withdraw is EXPLICIT: the draw pass then selects the CSM / plain variant on the very next frame
		// instead of sampling a page table nobody refreshed.
		Driven->SetVirtualShadowMap(Desc);
		Driven->SetVirtualShadowMapEnabled(false);
		return;
	}

	const std::vector<Maho::FVsmLightProjectionGpu>& Records = VirtualShadowMap->GetProjectionRecords();
	Desc.ProjectionCount = static_cast<std::uint32_t>((std::min)(
		Records.size(), static_cast<std::size_t>(Maho::KGPUDrivenVsmMaxProjections)));
	for (std::uint32_t Index = 0; Index < Desc.ProjectionCount; ++Index)
	{
		// Byte-for-byte the mechanism's record (the GPUDriven header mirrors it and `static_assert`s the
		// layout). `memcpy` rather than a field walk: the two structs are the same 176 B by contract.
		std::memcpy(&Desc.Projections[Index], &Records[Index], sizeof(Desc.Projections[Index]));
	}
	const Maho::FVsmDirectionalClipmap& Clipmap = VirtualShadowMap->GetClipmap();
	Desc.ClipmapLevelCount = Clipmap.IsValid() ? Clipmap.GetLevelCount() : 0u;
	Desc.NearLevelRadius   = VirtualShadowMap->GetNearLevelRadius();
	Desc.LocalShadowLightCount = 0u;
	for (const std::uint32_t Packed : VsmLocalShadowProjection)
	{
		if (Packed != 0u)
		{
			++Desc.LocalShadowLightCount;
		}
	}
	Desc.LocalShadowProjection = VsmLocalShadowProjection;

	const Maho::FVec3 ToSun = [&]() -> Maho::FVec3
	{
		Maho::FVec3 Direction{ 0.35f, 0.85f, 0.40f };
		if (Maho::ISceneMirror* const Mirror = Maho::GetSceneMirror())
		{
			const Maho::FVec3 Sun = Mirror->GetEnvironment().SunDirection;
			if (Sun.LengthSq() > Maho::KMathEpsilonSq)
			{
				Direction = Sun;
			}
		}
		return Direction.Normalized();
	}();

	const Maho::FVsmConfig Config = VirtualShadowMap->GetConfig();
	Desc.SunDirectionTowardLight = ToSun;
	Desc.PageTableBuffer = VirtualShadowMap->GetPageTableBuffer();
	Desc.PhysicalPool    = VirtualShadowMap->GetPhysicalPoolTexture();
	Desc.PoolDimTexels   = VirtualShadowMap->GetPhysicalPoolDimTexels();

	// The receiver footprint the SMRT cone scales its penumbra by: one pixel's world size, which is a
	// function of the live camera's `tan(fovY/2)` and the live render target's height.
	Maho::FRenderCamera Camera{};
	Maho::FRHIExtent2D  Extent = Kit->GetRenderExtent();
	if (Maho::ISceneMirror* const Mirror = Maho::GetSceneMirror())
	{
		const std::shared_ptr<const Maho::FRenderSceneSnapshot> Snapshot = Mirror->AcquireLatestSnapshot();
		if (Snapshot)
		{
			Camera = Snapshot->Camera;
		}
	}
	// `RayTuning.x` is the SMRT ray-length SCALE per unit of view depth, not a world-space length: the consumer
	// computes `RayLength = x * DistanceFromViewOrigin` per pixel, exactly UE's
	// `RayLength = VirtualShadowMap.SMRTRayLengthScale * DistanceFromViewOrigin`
	// (`VirtualShadowMapProjectionDirectional.ush:224-229`), whose scale default is `1.5`
	// (`VirtualShadowMapArray.cpp:499-506`). The `12.0f` that used to be published here was a full-screen
	// world-space constant -- it made every near receiver march past its own caster (shadows detaching from
	// contact points, the failure UE's comment above `:224-229` names) and every far one stop short.
	Desc.RayTuning = Maho::FVec4{ Config.SmrtRayLengthScale, 4.0f,
		static_cast<float>((std::max)(Config.SmrtNumSteps, 1u)), (std::max)(Config.DepthBias, 0.0f) };
	Desc.RayTuning2 = Maho::FVec4{ (std::max)(Config.SmrtExtrapolateSlope, 0.05f),
		VsmPixelWorldScale(Camera, Extent), Config.bEnableSmrt ? 1.0f : 0.0f, 1.0f };
	// The normal-bias scale: UE's `VirtualShadowMapGetNormalBiasLength` divides by `cot(halfFov)`, which is
	// the same number as multiplying by `tan(halfFovY)` -- the live camera's own lens, not a constant.
	Desc.TanHalfFieldOfViewY = std::tan(0.5f * (std::max)(Camera.FovYRadians, 1.0e-3f));
	// The producer's own half of the two-key switch: a publication that leaves this false is a WITHDRAWAL, so
	// `IsUsable()` (and therefore the arm decision) answers honestly instead of sampling a stale table.
	Desc.bEnabled = true;

	Driven->SetVirtualShadowMap(Desc);
	Driven->SetVirtualShadowMapEnabled(bVsmEffectiveEnabled);
}

void FSceneRendererModule::UpdateVirtualShadowMapState(std::uint64_t Frame)
{
	// ONE state update per frame. The renderer may reach this feature's `SetupPasses` before or after
	// `GPUDriven`'s own, and the `Gather` hook calls this same function from INSIDE that setup -- so
	// whichever caller runs first does the work and the other one is a no-op. Running it twice would
	// re-rank the local lights and re-publish the descriptor AFTER the view was already built from the
	// previous values, which is exactly the one-frame disagreement this split exists to remove.
	if (VsmStateFrame == Frame)
	{
		return;
	}
	VsmStateFrame   = Frame;
	bVsmPassPending = false;
	VsmFrameSnapshot.reset();

	// The A/B switch, read ONCE per process: `MAHO_VSM=0` forces the shipped four-cascade CSM PCF on the SAME
	// scene, which is how an acceptance run compares the two paths without rebuilding.
	if (!bVirtualShadowMapEnvRead)
	{
		bVirtualShadowMapEnvRead = true;
		char*  Value  = nullptr;
		size_t Length = 0;
		if (_dupenv_s(&Value, &Length, "MAHO_VSM") == 0 && Value != nullptr)
		{
			bVirtualShadowMapSwitch  = !(Value[0] == '0' && Value[1] == '\0');
			// An EXPLICIT `MAHO_VSM=1` is the acceptance hook that forces VSM even on a world large enough
			// for the scene-scale gate below; without it the gate wins and the CSM keeps the sun shadow.
			bVirtualShadowMapForceOn = (Value[0] == '1' && Value[1] == '\0');
			free(Value);
			MAHO_LOG_INFO("SceneRenderer",
				"virtual shadow map switch set by MAHO_VSM={} (force-on={})",
				bVirtualShadowMapSwitch ? "1" : "0", bVirtualShadowMapForceOn ? "yes" : "no");
		}
	}

	// Re-probed every frame: a hot-plugged / hot-unplugged plugin is picked up with no cached pointer.
	VirtualShadowMap = Maho::GetVirtualShadowMap();
	if (VirtualShadowMap == nullptr)
	{
		bVsmEffectiveEnabled = false;
		if (Driven != nullptr)
		{
			Driven->SetVirtualShadowMapEnabled(false);
			Driven->SetVirtualShadowMap({});
		}
		return;
	}

	const Maho::IRenderKitService* const Kit = Maho::GetRenderKit();
	const bool bHdr = (Kit != nullptr) && Kit->IsHdrPipelineEnabled();
	if (!bHdr || !bVirtualShadowMapSwitch)
	{
		bVsmEffectiveEnabled = false;
		PublishVirtualShadowMap();
		return;
	}

	Maho::ISceneMirror* const Mirror = Maho::GetSceneMirror();
	const std::shared_ptr<const Maho::FRenderSceneSnapshot> Snapshot =
		(Mirror != nullptr) ? Mirror->AcquireLatestSnapshot() : nullptr;
	if (!Snapshot)
	{
		return;
	}

	// ── Gap #4 / 4.2: the SCENE-SCALE GATE IS GONE ────────────────────────────────────────────────
	//
	// What used to live here was the prototype's own admission of defeat: above 128 primitives the
	// sixteen-box caster table could not describe a level, so the sun shadow was handed back to the
	// full-geometry CSM and the VSM channel was withdrawn. `RecordMeshPhysicalPageRaster` removes the
	// premise -- the page raster now draws the caller's REAL meshes with per-page AABB culling inside hard
	// budgets -- so the level runs on the VSM at every size, and the only remaining switch is the operator's
	// A/B (`MAHO_VSM=0`). `bVirtualShadowMapForceOn` therefore no longer gates anything: it is reported so an
	// A/B log can never mistake which path ran.
	//
	// Round 5 / U2: the channel is armed ONLY while the hook that RECORDS it really occupies `GPUDriven`'s
	// `Draw` stage. `PublishViews` turns this one flag into `bPublishCsmAtlas = !bVsmEffectiveEnabled`, i.e.
	// into "the four CSM caster views are / are not published", so arming it with no recorder in the table
	// would withdraw the sun's only shadow and put nothing in its place. This is a structural precondition
	// of the single-track design, not a scene fallback.
	if (!bVsmHookRegistered)
	{
		bVsmEffectiveEnabled = false;
		PublishVirtualShadowMap();
		return;
	}
	bVsmEffectiveEnabled = true;

	// The mechanism is initialized ONCE, lazily, at the first HDR frame: `Initialize` creates the physical
	// pool, the four SSBOs and its three pipelines, so it belongs on a frame boundary and never inside a pass.
	if (!VirtualShadowMap->IsInitialized())
	{
		Maho::FVsmConfig Config{};
		Config.PhysicalPoolPages       = KVsmPhysicalPoolPages;
		// SIXTEEN shadow-casting local lights (Round 5 / U2). The selection below is UE's own visibility
		// ranking (`ScreenRadius`, frustum first), NOT publish order: the importer's "nearest to the focus
		// first" order spends half the budget on the lamps behind the camera.
		//
		// @note `KGPUDrivenVsmMaxProjections` is the consumer's hard ceiling for the projection records
		//       (`17` clipmap levels + one face per spot / six per point light). The selection respects it
		//       explicitly, so a budget larger than the published table never turns into a record nobody
		//       fills; once the table is sized `17 + 16 * 6` the full sixteen are published.
		Config.MaxLocalLights          = KVsmLocalShadowLightBudget;
		Config.ClipmapFirstLevel       = Maho::KVsmClipmapFirstLevel;
		Config.ClipmapLastLevel        = Maho::KVsmClipmapLastLevel;
		Config.NearLevelRadius         = KVsmNearLevelRadius;
		// The page-dilation border keeps UE's DEFAULT (`0.05`, a FRACTION of one page --
		// `VirtualShadowMapArray.cpp:118-124`). It used to be forced to `0` here with the reasoning "the
		// sampler uses `texelFetch`, so a neighbour page's texels are never involved". That reasoning only
		// covers the sampler: the reason UE dilates is the page-table LOOKUP, which is a nearest-texel query
		// too -- a receiver within 5 % of a page edge must mark the neighbouring page or the SMRT cone's ray
		// origin (and any disocclusion) lands on a page nobody ever marked and answers "lit". A host that
		// overrides a mechanism's documented default is exactly the kind of silent divergence R0 forbids,
		// so the field is left alone.
		Config.bEnableReceiverMasks    = true;
		Config.bEnablePageCache        = true;
		Config.FramesStaticThreshold   = 4u;
		Config.SmrtNumSteps            = 8u;
		// The SMRT ray length is `SmrtRayLengthScale * view depth` (UE's default `1.5`,
		// `VirtualShadowMapArray.cpp:499-506`; consumed by `VirtualShadowMapProjectionDirectional.ush:229`).
		// A full-screen `MaxShadowRayLength` constant used to be published here; UE has no such quantity on
		// this path, so the field is gone and this is the ONE truth source for the directional ray length.
		Config.SmrtRayLengthScale      = 1.5f;
		Config.bEnableSmrt             = true;
		if (!VirtualShadowMap->Initialize(Config))
		{
			if (!bVirtualShadowMapWarned)
			{
				bVirtualShadowMapWarned = true;
				MAHO_LOG_WARN("SceneRenderer",
					"the VirtualShadowMap service refused to initialize on this device: the CSM PCF stays");
			}
			// The flag is the CSM's own gate (`bPublishCsmAtlas = !bVsmEffectiveEnabled`), so a mechanism
			// that never came up must not withdraw the cascades: "not initialized" IS "not effective".
			bVsmEffectiveEnabled = false;
			PublishVirtualShadowMap();
			return;
		}
	}

	const Maho::FRenderSceneEnvironment& Environment = Mirror->GetEnvironment();

	// ── 1) LIGHT: the sun becomes the 17-level clipmap, the casting local lights become projections ──
	const Maho::FVec3 ToSunVector = Environment.SunDirection.Normalized();
	const Maho::FVec3 ToSun = (ToSunVector.LengthSq() > Maho::KMathEpsilonSq) ? ToSunVector
																			  : Maho::FVec3{ 0.35f, 0.85f, 0.40f }.Normalized();
	Maho::FVsmDirectionalLightDesc Sun{};
	// The record carries the direction the LIGHT TRAVELS (its default is straight down), so the sun's
	// "toward the light" vector is negated here.
	Sun.LightDirection = Maho::FVec3{ -ToSun.X, -ToSun.Y, -ToSun.Z };
	Sun.ViewOrigin     = Snapshot->Camera.Position;
	Sun.FirstLevel     = 0u; // "use the configured ladder"
	Sun.LastLevel      = 0u;
	Sun.NearLevelRadius = 0.0f;
	if (!VirtualShadowMap->SetDirectionalLight(Sun) && !bVirtualShadowMapWarned)
	{
		bVirtualShadowMapWarned = true;
		MAHO_LOG_WARN("SceneRenderer", "the clipmap could not be built for the current sun");
	}

	// ── 1b) WHO gets a local shadow: UE's frustum-first / `ScreenRadius`-descending ranking ───────────
	//
	// The selection used to be "the first `MaxLocalLights` casting lights of `Environment.Lights`", i.e.
	// pure publish order -- which on an imported level spends half the budget on the lamps BEHIND the
	// camera. UE ranks a shadow-casting light by how much of the frame it can affect
	// (`Engine/Source/Runtime/Engine/Private/LocalLightSceneProxy.cpp:92-109`,
	// `Engine/Source/Runtime/Engine/Private/Components/SpotLightComponent.cpp:147-165`): a frustum test
	// first, then the screen-space radius the light's influence sphere projects to. `ScreenRadius` shrinks
	// with distance and (because it is computed from the DISTANCE, never from a projected screen position)
	// puts a light behind the camera at the bottom of the list -- exactly the property the old order lacked.
	//
	// The frustum the ranking tests against is extracted from the SAME view -> clip matrix the geometry is
	// rasterised with, so "inside the frame" means one thing to this ranking and to the cull.
	const Maho::FRHIExtent2D LightExtent = (Kit != nullptr) ? Kit->GetRenderExtent()
															: Maho::FRHIExtent2D{};
	Maho::FVec4 LightFrustum[Maho::KGPUDrivenFrustumPlaneCount]{};
	ExtractFrustumPlanes(ResolveVsmMainViewToClip(Snapshot->Camera, LightExtent, bHdr, Kit),
		LightFrustum);

	struct FLocalShadowCandidate
	{
		/// @brief The index into `Environment.Lights` (== `LightId` the fragment stage walks).
		std::uint32_t LightIndex   = 0u;
		float         ScreenRadius = 0.0f;
		bool          bInFrustum   = false;
	};
	std::vector<FLocalShadowCandidate> LightCandidates;
	LightCandidates.reserve(Environment.Lights.size());
	for (std::uint32_t Index = 0; Index < Environment.Lights.size(); ++Index)
	{
		const Maho::FRenderSceneLight& Source = Environment.Lights[Index];
		// `VsmLocalShadowProjection` is indexed by the light id, so its own size is a hard bound (a light
		// beyond it could never be looked up by the fragment stage).
		if (!Source.bCastShadow || Index >= Maho::KGPUDrivenVsmMaxLocalLights)
		{
			continue;
		}
		FLocalShadowCandidate Candidate{};
		Candidate.LightIndex   = Index;
		Candidate.ScreenRadius = VsmLocalLightScreenRadius(Snapshot->Camera, LightExtent, Source);
		Candidate.bInFrustum   = VsmLocalLightTouchesFrustum(LightFrustum, Source.Position,
			(Source.Radius > 0.0f) ? Source.Radius : 0.0f);
		LightCandidates.push_back(Candidate);
	}
	// Frustum first, then the screen radius. `stable_sort` keeps the publish order as the FINAL tie-break,
	// so two equally-sized lamps cannot swap slots from frame to frame -- a swap would re-allocate both
	// lights' projection records and therefore every page that references them.
	std::stable_sort(LightCandidates.begin(), LightCandidates.end(),
		[](const FLocalShadowCandidate& Lhs, const FLocalShadowCandidate& Rhs) noexcept
		{
			if (Lhs.bInFrustum != Rhs.bInFrustum)
			{
				return Lhs.bInFrustum;
			}
			return Lhs.ScreenRadius > Rhs.ScreenRadius;
		});

	// The casting local lights, in the SAME order `PublishSceneLights` publishes them, so
	// `LocalShadowProjection[lightIndex]` indexes the table the fragment stage walks.
	std::array<Maho::FVsmLocalLightDesc, KVsmLocalShadowLightBudget> LocalLights{};
	std::uint32_t LocalLightCount = 0u;
	VsmLocalShadowProjection.fill(0u);
	std::uint32_t ProjectionCursor = VirtualShadowMap->GetClipmap().IsValid()
		? VirtualShadowMap->GetClipmap().GetLevelCount() : 0u;
	const std::uint32_t MaxLocalLights = (std::min)(
		(std::min)(VirtualShadowMap->GetConfig().MaxLocalLights,
			static_cast<std::uint32_t>(LocalLights.size())),
		Maho::KGPUDrivenVsmMaxLocalLights);
	for (const FLocalShadowCandidate& Candidate : LightCandidates)
	{
		if (LocalLightCount >= MaxLocalLights)
		{
			break;
		}
		const std::uint32_t            Index  = Candidate.LightIndex;
		const Maho::FRenderSceneLight& Source = Environment.Lights[Index];
		Maho::FVsmLocalLightDesc Light{};
		Light.Type = (Source.Type == 1u) ? Maho::EVsmLightType::Spot : Maho::EVsmLightType::Point;
		Light.Position = Source.Position;
		Light.Direction = Source.Direction.Normalized();
		Light.Radius = (Source.Radius > 0.05f) ? Source.Radius : 0.05f;
		// The AUTHOR's emitting radius: the mechanism derives the local cone's angular size from it
		// (`ConeSin = SourceRadius / DistToLight`, `VirtualShadowMapProjectionSpot.ush:305`), so a level that
		// authors a 5 cm bulb gets a 5 cm bulb's penumbra. `0` (UE's component default) is a point light and
		// is passed through as such -- the shadow map is not the layer that invents a fixture size.
		Light.SourceRadius = Source.SourceRadius;
		// The mechanism's perspective face is built from the spot's half angle, so the cone the light shades
		// with and the cone its page table covers are the same one.
		Light.SpotHalfAngleRadians = (Light.Type == Maho::EVsmLightType::Spot)
			? std::acos((std::min)((std::max)(Source.CosOuterCone, -1.0f), 1.0f)) : 0.0f;
		Light.LightId = Index;
		Light.bCastShadow = true;
		const std::uint32_t FaceCount = (Light.Type == Maho::EVsmLightType::Point)
			? Maho::KVsmPointLightFaceCount : Maho::KVsmSpotLightFaceCount;
		// The consumer's projection table is the hard CEILING, and it is respected here rather than by
		// letting `SetVirtualShadowMap` truncate: a light whose faces fall off the end of that array would
		// leave `LocalShadowProjection[Index]` pointing at a record nobody fills, i.e. a shadow that reads
		// an unrelated projection. Stopping here publishes a truthful table at ANY capacity, so the full
		// sixteen appear the moment `KGPUDrivenVsmMaxProjections` is sized for them.
		if (ProjectionCursor + FaceCount > Maho::KGPUDrivenVsmMaxProjections)
		{
			break;
		}
		// `LocalShadowProjection` records the FIRST face of this light, +1 (0 means "no shadow").
		VsmLocalShadowProjection[Index] = ProjectionCursor + 1u;
		ProjectionCursor += FaceCount;
		LocalLights[LocalLightCount++] = Light;
	}
	if (!VirtualShadowMap->SetLocalLights(
			std::span<const Maho::FVsmLocalLightDesc>(LocalLights.data(), LocalLightCount)))
	{
		VsmLocalShadowProjection.fill(0u);
	}
	// F2: ONE line per process naming the local-shadow budget that really reached the projector.
	// `MaxLocalLights` is `Config.MaxLocalLights` (SIXTEEN after Round 5 / U2): the count below is what the
	// page table / SMRT actually received, not what the manifest asked for. A frame with NO published light
	// is skipped WITHOUT consuming the one-shot, so a scene that arms the mechanism before its lights exist
	// still reports the first meaningful frame (`--test-vsm` publishes its two lamps on frame 2).
	if (!bVsmLocalLightsLogged && !Environment.Lights.empty())
	{
		bVsmLocalLightsLogged = true;
		MAHO_LOG_INFO("SceneRenderer",
			"local shadow lights: {} of {} published lights project ({}-light budget, {} casters request it)",
			LocalLightCount, Environment.Lights.size(), MaxLocalLights,
			[&Environment]()
			{
				std::uint32_t Casters = 0u;
				for (const Maho::FRenderSceneLight& Light : Environment.Lights)
				{
					Casters += Light.bCastShadow ? 1u : 0u;
				}
				return Casters;
			}());
	}

	// ── 2) MARK: WHO produces this frame's pages ─────────────────────────────────────────────────────
	//
	// The RECEIVER list is built here and only here (a scene / camera change), and it is the CPU page
	// path's input only: M4-A marks the primary view's PIXELS, so the GPU chain never reads a world point
	// and this list is not a GPU input at all. Publishing an immutable view of it once per rebuild is what
	// lets the page pass run the CPU fallback without copying a thousand samples every frame.
	//
	// `MarkPagesCPU` / `UploadMarks` are deliberately NOT called here any more. They used to run EVERY
	// frame, i.e. this file was a second, unconditional page producer next to the mechanism -- rebuilding
	// the same page table twice per frame from two different truths. They now run only when the GPU page
	// chain is unavailable or one of its three recordings refuses (see the pass body in section 3): one
	// producer per frame, and exactly one fallback branch.
	if (!bVsmSceneBuilt || (Snapshot->Camera.Position - VsmLastViewOrigin).LengthSq() > 1.0f)
	{
		BuildVirtualShadowMapScene(*Snapshot);
		VsmLastViewOrigin = Snapshot->Camera.Position;
		VsmReceiverView = std::make_shared<std::vector<Maho::FVsmReceiverSample>>(VsmReceivers);
	}

	// ── 3) PUBLISH: what the fragment variant samples ────────────────────────────────────────────────
	//
	// The publication lives in the STATE half even though it is the last step of it: `GPUDriven` copies the
	// descriptor while it builds the frame's view (right after this update), and a publication that
	// happened later would arm `GD_VIRTUAL_SHADOW_MAP` one frame late -- the same one-frame lag the pass
	// recording used to have, moved to a different quantity.
	PublishVirtualShadowMap();

	// The RECORD half consumes exactly this frame's snapshot and this frame's state: one snapshot per
	// frame keeps the page table and the page marker's view -> clip matrix from coming from two frames.
	VsmFrameSnapshot = Snapshot;
	bVsmPassPending  = true;
}

void FSceneRendererModule::RecordVirtualShadowMapPass(Maho::IRDGBuilder& RDG)
{
	// Exactly ONE recording per frame: the physical page pool has a single writer, and `GPUDriven` fires
	// the `Draw` stage once per VIEW (a published CSM cascade view would fire it a second time).
	if (!bVsmPassPending)
	{
		return;
	}
	bVsmPassPending = false;

	const std::shared_ptr<const Maho::FRenderSceneSnapshot>& Snapshot = VsmFrameSnapshot;
	// Re-probed rather than trusted: `Draw` is a stage of a DIFFERENT DLL, and a hot-unplug between this
	// frame's state update and this call must not be dereferenced.
	const Maho::IRenderKitService* const Kit = Maho::GetRenderKit();
	if (VirtualShadowMap == nullptr || !bVsmEffectiveEnabled || !Snapshot || Kit == nullptr)
	{
		return;
	}
	const bool bHdr = Kit->IsHdrPipelineEnabled();

	// ── 3) RECORD: the GPU page chain, then the page raster -- ONE pass, in the ONLY legal order ────
	//
	// `IVirtualShadowMap.h` states the order as a hard correctness constraint, not a preference:
	//
	//   Depth -> GpuPageMarking -> GpuPageAllocation -> GpuPageWorkItems -> PhysicalPageRaster -> Draw
	//
	// Every arrow is a data dependence with a UE line behind it, and EVERY one of them is satisfied by
	// recording the four calls below into ONE command list, in this order:
	//
	//   * **coarse pages BEFORE pixel pages.** Both halves are plain stores into the request-flag table, so
	//     the pixel page must be able to OVERWRITE a coarse page that lands on the same address
	//     (`Engine/Source/Runtime/Renderer/Private/VirtualShadowMaps/VirtualShadowMapArray.cpp:2076-2081`,
	//     "Mark coarse pages ... Must do this *first*"). The PIXEL half that overwrites them is the same
	//     function's per-receiver marking dispatch (`VirtualShadowMapArray.cpp:2158-2270`: a page is appended
	//     for every receiver sample, and the dispatch is sized `ceil(ceil(extent / stride) / 8)` at
	//     `:2238-2240, 2265-2270`), which is exactly why it has to come AFTER the coarse write. Both halves
	//     are recorded INSIDE `RecordGpuPageMarking` (`UploadGpuPageCoarseFlags` writes `VsmMarkCoarsePages`'
	//     reference first, then the kernel's plain stores overwrite the pixel pages), so the constraint is
	//     met by the single call below and must not be re-created here.
	//   * **marking -> allocation.** The allocator consumes THIS frame's request flags; a one-frame lag is
	//     exactly "marked but never mapped" (`VirtualShadowMapArray.cpp:2339-2392`).
	//   * **allocation -> work items.** The build stage reads `PagesToRaster` / `RasterCount`, both produced
	//     by the allocator in this same frame, and writes neither.
	//   * **work items -> page raster.** The raster consumes the per-page work the build stage produced
	//     (`DispatchArgs` / `PageClip` / `DrawCommands`).
	//   * **page raster -> draw.** Shading samples the page table the allocation rebuilt, so a page must
	//     have been rasterised before it is sampled (the pool claim below is what orders that half).
	//
	// All four are RECORDED, never submitted: the render graph owns submission and the frame's ordering
	// (no `WaitIdle`, no readback -- R16). ONE pass (not four) is what makes the sequence a property of a
	// single command list instead of a hope about task order.
	//
	// When the chain cannot legally record (see the format / buffer gate below), this SAME pass records the
	// CPU page path instead -- `MarkPagesCPU` -> `UploadMarks` -> the raster. One branch decides between two
	// producers; there is no third path and no second, unconditional producer outside the pass.
	//
	// The raster itself has TWO entry points, ONE pass slot:
	//   * `FVsmMeshCasters` is the REAL-geometry path: every record names an already-uploaded position
	//     stream + index buffer and its own model matrix, so the pool receives the level's actual triangles
	//     and the mechanism culls them per page (zero copies, zero uploads, no per-primitive CPU work).
	//   * the flattened box stream is the ANALYTIC fallback, used only when no primitive could resolve a
	//     resident mesh. It is the pre-Gap-#4 path, byte for byte.
	const Maho::IRHI* const RhiProbe = Maho::GetRHI();
	// Which producer the frame's pages come from, decided on THIS thread and reported below: the acceptance
	// question "did the GPU chain really take over" must be answerable from the log, not only from a picture.
	bool bVsmGpuPageChainArmedThisFrame = false;
	if (RhiProbe != nullptr && VirtualShadowMap->IsGpuInitialized())
	{
		// The FALLBACK caster list lives in ONE resident vertex buffer, re-created only when it grew.
		const std::uint32_t NeededVertices = static_cast<std::uint32_t>(VsmCasterPositions.size() / 3u);
		if (bVsmCastersDirty && NeededVertices >= 3u)
		{
			Maho::IRHI* const Rhi = Maho::GetRHI();
			const std::uint64_t NeededBytes = static_cast<std::uint64_t>(VsmCasterPositions.size())
				* sizeof(float);
			if (!VsmCasterBuffer.IsValid() || NeededBytes > static_cast<std::uint64_t>(VsmCasterCapacity))
			{
				if (VsmCasterBuffer.IsValid())
				{
					Rhi->DestroyBuffer(VsmCasterBuffer);
					VsmCasterBuffer = {};
				}
				Maho::FRHIBufferDesc Desc{};
				Desc.SizeBytes = NeededBytes;
				Desc.Usage     = Maho::ERHIBufferUsage::Vertex | Maho::ERHIBufferUsage::TransferDst;
				Desc.Memory    = Maho::ERHIMemoryUsage::GpuOnly;
				Desc.DebugName = "SceneRenderer.VsmCasters";
				VsmCasterBuffer = Rhi->CreateBuffer(Desc);
				VsmCasterCapacity = VsmCasterBuffer.IsValid() ? static_cast<std::uint32_t>(NeededBytes) : 0u;
			}
			if (VsmCasterBuffer.IsValid())
			{
				(void)Rhi->UploadBuffer(VsmCasterBuffer,
					std::as_bytes(std::span<const float>(VsmCasterPositions)));
				VsmCasterVertexCount = NeededVertices;
				bVsmCastersDirty     = false;
			}
		}

		const bool bUseMeshCasters = !VsmMeshCasters.empty();
		const bool bUseBoxCasters  = !bUseMeshCasters && VsmCasterBuffer.IsValid()
			&& VsmCasterVertexCount >= 3u;
		if (bUseMeshCasters || bUseBoxCasters)
		{
			const Maho::FRHITextureHandle Pool = VirtualShadowMap->GetPhysicalPoolTexture();
			const std::uint32_t           PoolDim = VirtualShadowMap->GetPhysicalPoolDimTexels();
			if (Pool.IsValid() && PoolDim > 0u)
			{
				Maho::FRHITextureDesc PoolDesc{};
				PoolDesc.Width     = PoolDim;
				PoolDesc.Height    = PoolDim;
				PoolDesc.Format    = Maho::ERHIFormat::R32_UInt;
				PoolDesc.Usage     = Maho::ERHITextureUsage::Sampled;
				PoolDesc.DebugName = "SceneRenderer.VsmPhysicalPool";
				// Imported (not created) and claimed as a WRITER in its POST-pass state: that claim is what
				// orders this pass before `GPUDriven.Draw`, which claims the same graph resource as a reader.
				const Maho::FRDGTextureHandle PoolGraph = RDG.ImportExternalTexture(
					"SceneRenderer.VsmPhysicalPool", Pool, PoolDesc, Maho::ERHITextureState::ShaderRead);
				// The layout cursor is decided ENTIRELY on the setup thread: a value written from the pass
				// BODY would be a cross-thread race against this very read (the two ring slots overlap), and
				// the mechanism's own cursor never leaves `ColorAttachment`, so a lost transition is a
				// validation error rather than a wrong picture.
				const bool bNeedRestore = bVsmPoolInShaderRead;

				// ── The frame's depth and its view extent: what the page marker would consume ────────────────
				//
				// `DepthGraph` is imported on the setup thread and resolved to its RHI handle inside the pass
				// body (`Context.GetRHITexture`); the pass declares the READ only while the chain is armed,
				// and that declaration is what emits the `-> ShaderRead` transition the Setup stage's clear
				// left behind and what orders this pass against the depth writer instead of racing it.
				const Maho::FRHIExtent2D      ChainExtent       = Kit->GetRenderExtent();
				const bool                    bChainExtentValid = ChainExtent.Width > 0u
					&& ChainExtent.Height > 0u;
				const Maho::FRDGTextureHandle DepthGraph = RDG.ImportRenderTarget(Maho::KRTScene3DDepth);

				// ── Can the GPU page chain legally record THIS frame? ────────────────────────────────
				//
				// Every condition is READ from live state — no constant, no switch:
				//
				//  1. **The depth carries a format M4-A can sample.** M4-A compiles BOTH variants — `R32_UInt`
				//     float bits (`uniform usampler2D` + `uintBitsToFloat`) and the engine's own `D32_SFloat`
				//     (`IRenderKitService`'s `"Scene3DDepth"`, `RenderKitModule.cpp:132`) — and
				//     `FVsmGpuPageMarkingPassDesc::DepthFormat` tells it which one to bind. A `D32_SFloat` view
				//     cannot be bound to a `usampler2D`, so the format has to CHOOSE the sampler; any other
				//     format is refused by the pass with a message instead of a mismatched descriptor.
				//  2. **The depth handle and the view extent exist** — a zero-sized target has no pixel to
				//     walk and would make `RadiusScreen` infinite.
				//  3. **The three M4 buffers are live.** They are the PUBLIC mirror of the module's own
				//     `bGpuPagePipeline` (`InitializeGpuPagePipeline` creates them, `ReleaseGpuPagePipeline`
				//     invalidates them), so an invalid handle here is exactly "the GPU page chain is off".
				//  4. **A pass consumes the chain's own page list** (`IsGpuPageRasterAvailable()`). This is the
				//     condition that matters most and the one that is currently FALSE: the chain's page list
				//     only exists on the device, and the mesh page raster can only be recorded from a page list
				//     the host can name (every caster is its own GPU-resident buffer with its own
				//     `LocalToWorld`). Arming without that consumer hands the raster an EMPTY page set — the
				//     pool is initialised and no page is redrawn, i.e. no shadow at all — so the gate stays
				//     shut and the reason is logged (`ReportCpuPagePathWhileChainLive`).
				const Maho::ERHIFormat SceneDepthFormat = Kit->GetSceneDepthFormat();
				const bool bDepthFormatIsVsmContract = SceneDepthFormat == Maho::ERHIFormat::R32_UInt
					|| SceneDepthFormat == Maho::ERHIFormat::D32_SFloat;
				const bool bPageRasterConsumesWorkItems = VirtualShadowMap->IsGpuPageRasterAvailable();
				const bool bGpuPageChainArmed = DepthGraph.IsValid() && bChainExtentValid
					&& bDepthFormatIsVsmContract && bPageRasterConsumesWorkItems
					&& VirtualShadowMap->GetGpuPageRequestFlagsBuffer().IsValid()
					&& VirtualShadowMap->GetGpuPageRasterListBuffer().IsValid()
					&& VirtualShadowMap->GetGpuPageIndirectArgsBuffer().IsValid();
				bVsmGpuPageChainArmedThisFrame = bGpuPageChainArmed;

				// ── The chain's descs: THIS frame's view / camera, nothing invented ──────────────────
				//
				// Built only while the chain is armed. Every field is a quantity the frame already owns,
				// and the two matrices are the halves of the VERY matrix the scene depth is rasterised
				// with (`ResolveVsmMainViewToClip`, i.e. `MainView.ViewProj`):
				//   * `InvViewProj` — `Maho::PostProcessInvertMatrix(ViewToClip)`, the engine's ONE general
				//     4x4 inverse (`PostProcess/IPostProcess.h`), not a second hand-rolled one. The kernel
				//     reprojects `(pixel + 0.5) * ScreenParams.zw` back to world through it
				//     (`VirtualShadowMapPageMarking.usf:403-422`), so the pair has to be the EXACT inverse
				//     of the matrix the depth was written with.
				//   * `ViewToClip` — from the same camera and the same extent, in the same Vulkan Y-down
				//     Reverse-Z convention. The kernel reads two pieces of it and no more: the `(0,0)` /
				//     `(1,1)` diagonal (a pixel COUNT -> `RadiusScreen`) and the depth column (device depth
				//     -> `clip.w`) (`VirtualShadowMapProjectionCommon.ush:33-55`).
				//   * `ViewSizeAndInvSize` / `ScreenParams` — `Kit->GetRenderExtent()` and its reciprocal:
				//     the extent the 3D target (and therefore the depth) was sized with.
				//   * `CameraOrigin` — `Snapshot->Camera.Position`, this frame's camera.
				Maho::FVsmGpuPageMarkingPassDesc ChainMarking{};
				if (bGpuPageChainArmed)
				{
					const Maho::FMat4 ChainViewToClip =
						ResolveVsmMainViewToClip(Snapshot->Camera, ChainExtent, bHdr, Kit);
					ChainMarking.ProjectionBuffer = VirtualShadowMap->GetProjectionBuffer();
					ChainMarking.InvViewProj      = Maho::PostProcessInvertMatrix(ChainViewToClip);
					ChainMarking.ViewToClip       = ChainViewToClip;
					ChainMarking.ViewSizeAndInvSize = Maho::FVec4{
						static_cast<float>(ChainExtent.Width), static_cast<float>(ChainExtent.Height),
						1.0f / static_cast<float>(ChainExtent.Width),
						1.0f / static_cast<float>(ChainExtent.Height) };
					// The same four numbers under the second name UE gives them: `ScreenParams` is the
					// pixel-centre map the kernel walks, `ViewSizeAndInvSize` is the footprint's
					// denominator (`VirtualShadowMapProjectionCommon.ush:42`). They describe ONE extent,
					// so they carry one value here instead of two that can drift apart.
					ChainMarking.ScreenParams = ChainMarking.ViewSizeAndInvSize;
					ChainMarking.CameraOrigin = Snapshot->Camera.Position;
					// The LIVE depth carrier, so the marker binds the sampler flavour that matches the
					// attachment (`usampler2D` for `R32_UInt` float bits, `sampler2D` for `D32_SFloat`).
					ChainMarking.DepthFormat = SceneDepthFormat;
					// `RequestFlags` is left INVALID on purpose: the module then owns the table, clears it
					// at the tail of its own allocation pass and the caller never has to know its length.
					// `DepthTexture` is resolved in the pass body, where the graph hands the pass the RHI
					// handle (`Context.GetRHITexture`).
				}

				// Captured BY VALUE: the pass records on a worker, long after this frame's setup body
				// returned, so the caster list must be the one this frame's page pass draws.
				const Maho::FRHIBufferHandle CasterBuffer = VsmCasterBuffer;
				const std::uint32_t          CasterVertices = VsmCasterVertexCount;
				// The real-mesh list is captured by value for the same reason (it is rebuilt only on a scene
				// change, so this is a copy of a few hundred POD records, not of any geometry).
				std::vector<Maho::FVsmMeshCasterDraw> MeshCasters = bUseMeshCasters ? VsmMeshCasters
																				   : std::vector<Maho::FVsmMeshCasterDraw>{};
				// The CPU fallback's input: immutable, replaced only when the scene was rebuilt.
				const std::shared_ptr<const std::vector<Maho::FVsmReceiverSample>> ReceiverView = VsmReceiverView;
				if (RDG.AddPass("SceneRenderer.VirtualShadowMap",
						[PoolGraph, Pool, bNeedRestore, CasterBuffer, CasterVertices, MeshCasters, DepthGraph,
							bGpuPageChainArmed, ChainMarking, ReceiverView](
							Maho::IRDGPassBuilder& Pass) -> Maho::FRDGExecuteFn
						{
							Pass.WriteTexture(PoolGraph, Maho::ERHITextureState::ShaderRead);
							if (bGpuPageChainArmed)
							{
								// Only the ARMED chain reads the depth: a claim the CPU path does not
								// make would turn into a WAR edge that holds the draw's depth write
								// behind this pass for nothing.
								Pass.ReadTexture(DepthGraph, Maho::ERHITextureState::ShaderRead);
							}
							return [Pool, bNeedRestore, CasterBuffer, CasterVertices, MeshCasters, DepthGraph,
									   bGpuPageChainArmed, ChainMarking, ReceiverView](
									   const Maho::FRDGPassContext& Context)
							{
								Maho::IRHI* const Rhi = Maho::GetRHI();
								Maho::IVirtualShadowMapService* const Service = Maho::GetVirtualShadowMap();
								if (Rhi == nullptr || Service == nullptr)
								{
									return;
								}
								Maho::IRHICommandList& List = Context.CommandList;

								// ── (a) M4-A -> M4-B -> M4-C, in the interface's fixed order ──────────
								//
								// `bGpuPageTableOwned` is the moment the chain's OUTPUT exists: from the successful
								// allocation on, the page table belongs to the GPU and no CPU path may write it
								// again this frame (a second writer of virtual -> physical is how a page silently
								// aliases another page). That is why the flag is set by the ALLOCATION, not by
								// the whole chain.
								bool bGpuPageTableOwned = false;
								if (bGpuPageChainArmed)
								{
									Maho::FVsmGpuPageMarkingPassDesc Marking = ChainMarking;
									Marking.DepthTexture = Context.GetRHITexture(DepthGraph);
									if (Service->RecordGpuPageMarking(*Rhi, List, Marking))
									{
										// `FrameIndex` is the allocator's cross-frame stamp, and the graph's
										// own frame number is what this frame IS — so the four page lists
										// age at exactly the rate the frames do. Every handle stays
										// invalid: the module binds the buffers it created (the same ones
										// `GetGpuPageRequestFlagsBuffer` & co. publish) and records the
										// `PageTable -> PageTablePrev` copy that pair exists for.
										Maho::FVsmGpuPageAllocationPassDesc Allocation{};
										Allocation.FrameIndex =
											static_cast<std::uint32_t>(Context.FrameNumber);
										bGpuPageTableOwned = Service->RecordGpuPageAllocation(
											*Rhi, List, Allocation);
									}
									if (bGpuPageTableOwned)
									{
										// `CasterRangePerPage` stays invalid: that is the DOCUMENTED O6
										// state (`FVsmGpuPageWorkItemPassDesc`), and the unit then binds
										// its own zeroed range, i.e. a legal zero-work draw. Nothing here
										// invents a caster range. A refusal HERE leaves the allocator's
										// table in place with no work list, i.e. an empty frame — the one
										// legal answer, because the CPU path may no longer touch the
										// table (see the flag's note above).
										const Maho::FVsmGpuPageWorkItemPassDesc WorkItems{};
										(void)Service->RecordGpuPageWorkItems(*Rhi, List, WorkItems);
										// The allocation REBUILT the page table, and the frame's DRAW
										// samples it without claiming it through the graph (GPUDriven
										// binds the published raw handle). Publishing the write to the
										// following command lists is therefore this pass's job: one
										// storage-write -> shader-read barrier, with no list-local reader
										// after it, so it costs one op and closes the chain's only
										// cross-pass hazard.
										List.BufferBarrier(Service->GetPageTableBuffer(),
											Maho::ERHIBufferState::StorageReadWrite,
											Maho::ERHIBufferState::ShaderRead);
									}
								}

								// ── (b) The CPU page path: the ONE fallback branch ───────────────────
								//
								// Two ways the GPU path can be unavailable, and both land HERE:
								//   * the setup-time gate already said so (`bGpuPageChainArmed == false`), or
								//   * the MARKING was refused (`bGpuPageTableOwned == false`), i.e. the chain
								//     never reached the stage that owns the page table.
								// Both run the SAME, already shipped sequence (`MarkPagesCPU` ->
								// `UploadMarks`), which fills the CPU page table AND the raster item list
								// the page raster below draws. There is no third path.
								//
								// It runs in the PASS BODY rather than on the setup thread because a
								// recording's refusal is only knowable once a command list exists. That is
								// safe here: the body records into this frame's slot after the host waited
								// the previous submit, and the next frame's setup starts only after THIS
								// frame's submit, so the service's CPU mirrors have no concurrent reader.
								// (The module logs the concrete reason for every refusal, so this file
								// adds no second diagnostic.)
								if (!bGpuPageTableOwned && ReceiverView != nullptr && !ReceiverView->empty())
								{
									std::vector<Maho::FVsmPageMark> Marks;
									if (Service->MarkPagesCPU(*ReceiverView, Marks))
									{
										(void)Service->UploadMarks(Marks);
									}
								}

								// ── (c) The page raster, LAST ───────────────────────────────────────
								//
								// The mechanism's own cursor is pinned at `ColorAttachment` (its raster pass
								// "ensures" that state and early-returns), so this feature owns the ONE pair
								// of transitions it cannot know about: restore the pool before the call, hand
								// it to the sampler after it.
								if (bNeedRestore)
								{
									List.TransitionTexture(Pool, Maho::ERHITextureState::ShaderRead,
										Maho::ERHITextureState::ColorAttachment);
								}
								// WHICH pages this raster may draw. `nullptr` means "the pages this frame
								// marked" — true only while the CPU path is the producer. Once the GPU allocation
								// owns the page table, the CPU list describes the PREVIOUS producer's page slots
								// and the allocator may have reassigned them, so drawing it would put one
								// page's depth under another page's address; that case therefore passes an
								// EMPTY set, which is the honest statement of "this frame's pages are
								// GPU-resident" (clear the pool, redraw no CPU-scheduled page).
								//
								// NOTE: that arm is only COMPLETE once a raster consumes M4-C's own page list
								// (`GetGpuPageRasterListBuffer()` / `GetGpuPageIndirectArgsBuffer()`). Until
								// that consumer exists the pool is cleared and no page is redrawn -- the
								// documented remaining half of the M4 chain, which this pass must NOT paper
								// over with a second, CPU-fed page list.
								const std::vector<Maho::FVsmPageRasterItem> NoCpuPages;
								const std::vector<Maho::FVsmPageRasterItem>* const Pages =
									bGpuPageTableOwned ? &NoCpuPages : nullptr;
								if (!MeshCasters.empty())
								{
									Maho::FVsmMeshPageRasterDesc Raster{};
									Raster.Casters         = std::span<const Maho::FVsmMeshCasterDraw>(
                                        MeshCasters.data(), MeshCasters.size());
									Raster.Pages           = Pages;
									Raster.bClearPool      = true;
									Raster.MaxDrawsPerPage = Maho::KVsmMeshRasterMaxDrawsPerPage;
									(void)Service->RecordMeshPhysicalPageRaster(*Rhi, List, Raster);
								}
								else if (CasterBuffer.IsValid() && CasterVertices >= 3u)
								{
									Maho::FVsmPageRasterDesc Raster{};
									Raster.CasterVertexBuffer = CasterBuffer;
									Raster.VertexCount        = CasterVertices;
									Raster.Pages              = Pages;
									Raster.bClearPool         = true;
									(void)Service->RecordPhysicalPageRaster(*Rhi, List, Raster);
								}
								List.TransitionTexture(Pool, Maho::ERHITextureState::ColorAttachment,
									Maho::ERHITextureState::ShaderRead);
							};
						}).IsValid())
				{
					// This frame's pass leaves the pool in `ShaderRead`, so the NEXT frame restores it first.
					bVsmPoolInShaderRead = true;
				}
			}
		}
	}

	// ── 4) REPORT: the real-geometry activation line (a warning, so it survives a Shipping build) ────
	//
	// The line names exactly what the acceptance gate looks for: how many projection records the table
	// carries (17 clipmap levels + the local faces the budget published), how many REAL meshes were handed
	// to the page raster and how many triangles they are, how many receivers marked pages and how many
	// pages the cache asked to render, and how many local casting lights really reached the projection
	// table.
	//
	// It is printed on the first frame that has actually RASTERISED a pass (the counters it reports are
	// written by the pass BODY, which runs after this setup body, so reporting on the first armed frame
	// would always name zero pages), or on the third armed frame at the latest so a host whose raster never
	// runs still gets its one line.
	++VsmArmedFrameCount;
	const Maho::FVsmMeshRasterStats MeshStats = VirtualShadowMap->GetMeshRasterStats();
	if (!bVirtualShadowMapLogged
		&& (MeshStats.FramesRasterised > 0u || VsmArmedFrameCount >= 3u))
	{
		bVirtualShadowMapLogged = true;
		const Maho::FVsmStats Stats = VirtualShadowMap->GetStats();
		std::uint32_t CastingLights = 0u;
		for (const std::uint32_t Packed : VsmLocalShadowProjection)
		{
			CastingLights += (Packed != 0u) ? 1u : 0u;
		}
		MAHO_LOG_WARN("SceneRenderer",
			"3A virtual shadow map armed (real geometry): {} projection(s), {} real mesh caster(s) "
			"({} triangle(s) of {} candidate primitive(s)), {} page(s) rasterised ({} mesh draw(s), "
			"{} receiver sample(s), {} page(s) scheduled, near radius {:.1f} m), {} local casting light(s), "
			"page producer {}",
			VirtualShadowMap->GetProjectionCount(), VsmMeshCasters.size(), VsmMeshCasterTriangles,
			VsmMeshCasterCandidates, MeshStats.PagesRasterised, MeshStats.DrawsRecorded,
			VsmReceivers.size(), Stats.RenderedPages,
			static_cast<double>(VirtualShadowMap->GetNearLevelRadius()), CastingLights,
			bVsmGpuPageChainArmedThisFrame
				? "GPU page chain (armed: marking -> allocation -> work items)"
				: "CPU page path (marking -> upload -> raster)");
	}
}
