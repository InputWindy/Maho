/// @file
/// GI AND SDF FEEDER translation unit of the `SceneRenderer` plugin.
///
/// It owns the indirect-radiance producers the engine's `SurfaceCache` consumes: the six-face mesh cards a
/// static primitive is registered as, the card G-buffer uploads, the L2 sky-SH bake (CPU and the cache's
/// own sky cube), the lazily initialized `VoxelSDF` clipmap with one occluder instance per GI object, the
/// thin normal + roughness G-buffer pass, and the screen-probe-gather / hybrid-reflection indirect channel.
///
/// The anonymous namespace at the top holds the channel's budgets, the card radius clamps and the two sky
/// helpers -- all of them local to this TU, which is what keeps 'changing shadows' from recompiling GI.
#include "SceneRendererInternal.h"

using namespace Maho::SceneRendererInternal;

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// W0.2 / M10-G1: the SurfaceCache + L2 sky SH indirect channel
// ══════════════════════════════════════════════════════════════════════════════════════════════════

namespace
{

/// @brief How many scene objects this feature registers with `SurfaceCache`.
///
/// Gap #2 / 2.2 raised this from ten to SIXTY-FOUR, and the reason is a real UE level rather than a
/// bigger number: a converted factory hall is one room whose indirect light comes from its floor, its
/// four walls, its roof, a dozen machines and the corridor beyond -- ten box objects described the
/// floor and three walls of it. The cache's card ceiling is `KSurfaceCacheMaxCards` and a box yields SIX
/// cards, so 64 objects is 384 cards: comfortably inside the 512-card table and inside a `2048` atlas
/// (1024 physical pages of 128 texels), and the `static_assert` below is what makes the pair impossible
/// to drift apart.
///
/// It is a HARD, documented bound rather than a silent truncation: `SyncSurfaceCacheGiObjects` ranks by
/// apparent size and the truncation is reported once with both numbers.
inline constexpr std::uint32_t KMaxGiObjects = 64u;

/// @brief How many of those objects also compose a `VoxelSDF` occluder (W3-R3).
///
/// THE DFAO's coverage bound. Before this wave the distance field only ever received the handful of GI
/// objects registered in the first frames, so a camera standing in the middle of the hall had no occluder for
/// the roof, the pillars or the crates it was looking at and the cone trace answered "open sky" everywhere --
/// the "the field is installed but nothing is occluded" state. The set is now the FULL
/// `SyncSurfaceCacheGiObjects` selection (which already ranks by apparent solid angle, so "the core buildings,
/// pillars, crates and ceiling around the camera" IS what it picks), and `KMaxGiObjects` is the cap.
///
/// Every occluder shares ONE baked unit-cube block (`SdfUnitCubeAssetId`), so 64 boxes cost 64 instance
/// records and one SDF block: no extra texture memory at all.
inline constexpr std::uint32_t KMaxSdfOccluders = 64u;
static_assert(KMaxGiObjects <= KMaxSdfOccluders,
	"the DFAO occluder bound must not be tighter than the GI object selection, or a registered object would "
	"silently compose no occluder");
static_assert(KMaxSdfOccluders <= Maho::KVoxelSdfMaxInstances,
	"the plugin's own instance table must hold every occluder this feature composes");

/// @brief How many NEW card objects one frame may register (`6` cards each, so `48` uploads).
///
/// A registration is not free: it allocates atlas pages, projects six cards, software-rasterises each
/// card's static G-Buffer and stages the bytes. Registering 64 objects in ONE frame would stage 384
/// cards, which is six times the per-frame staging guarantee (`SC-04`'s whole-frame-of-64-cards slot) and
/// would therefore REFUSE most of them. Eight objects per frame drains a 64-object scene in eight
/// frames -- inside the `--frames=25` acceptance run -- and never exceeds the staging budget.
inline constexpr std::uint32_t KMaxGiObjectRegistrationsPerFrame = 8u;

/// @brief The world-space radius window a NEW card object must fall inside (`KMaxGiObjects` slots).
///
/// A card is an INDIRECT LIGHT probe, not a copy of the level, so the useful occupants are the pieces of
/// real architecture the camera can see. An imported UE world holds 11,002 instances: a sky sphere
/// (`radius > 200 m`) would pay for six cards that only ever describe empty sky, and a 3 cm debris shard
/// whose six faces are a few texels of the atlas contributes a colour the relight cannot even resolve.
/// The window only orders the PREFERENCE -- `SyncSurfaceCacheGiObjects` falls back to the unfiltered list
/// when a scene consists of nothing else, so the channel never silently dies on an exotic scene.
///
/// `200 m` (up from `80`) is what a factory hall or a castle courtyard needs: its enclosing walls are
/// single objects tens of metres across, and the old ceiling rejected exactly those.
inline constexpr float KMaxGiCardRadius = 200.0f;

/// @brief The lower end of the same window: below this the cards are atlas noise rather than a surface.
inline constexpr float KMinGiCardRadius = 0.20f;

static_assert(KMaxGiObjects * 6u <= Maho::KSurfaceCacheMaxCards,
	"sixty-four objects x six faces must still fit the cache's card ceiling: one object more would be "
	"silently rejected by `RegisterObject` and the extra budget would be a lie");

/// @brief `true` when two affine transforms agree on every element (the change detector of an instance).
[[nodiscard]] bool SameMatrix(const Maho::FMat4& Left, const Maho::FMat4& Right) noexcept
{
	bool bSame = true;
	for (std::uint32_t Row = 0; Row < 4u; ++Row)
	{
		for (std::uint32_t Column = 0; Column < 4u; ++Column)
		{
			bSame = bSame && (Left.At(Row, Column) == Right.At(Row, Column));
		}
	}
	return bSame;
}

/// @brief The analytic dome the L2 SH of this channel is baked from -- scaled to linear sky RADIANCE.
///
/// ONE producer for BOTH halves of the GI bake: `BakeSurfaceCacheSkySh` projects this dome onto the nine L2
/// basis functions for the main view, and `RecordSurfaceCacheSkyBake` hands the SAME parameters to
/// `ISurfaceCacheService::BakeSkyCubeAndSH` for the cards. That is what makes "the ambient the cards
/// receive" and "the ambient the main view receives" the same sky instead of two hand-tuned domes that
/// happen to look similar.
///
/// The colours are `Environment.SkyColor` proportions multiplied by `SkyIntensity`, because the dome
/// function (`SkyDomeGradient` / `SkyDomeRadiance`) is unitless: the scale is the physical radiance.
[[nodiscard]] Maho::FSkyDomeParams MakeGiSkyDome(const Maho::FRenderSceneEnvironment& Environment,
	float SkyScale) noexcept
{
	Maho::FSkyDomeParams Dome{};
	Dome.ZenithColor    = Maho::FVec3{ Environment.SkyColor.X, Environment.SkyColor.Y,
		   Environment.SkyColor.Z } * SkyScale;
	// The horizon is the SAME sky radiance -- no extra `1.25x / 1.15x / 1.05x` warm lift. That lift was a
	// hand-tuned "make the horizon pretty" that also raised the AMBIENT the cards integrate by up to a
	// quarter, i.e. a second, undocumented exposure change on top of the scene's own calibration.
	Dome.HorizonColor   = Maho::FVec3{ Environment.SkyColor.X, Environment.SkyColor.Y,
		   Environment.SkyColor.Z } * SkyScale;
	// The ground bounce is ALREADY a linear radiance (`Environment.GroundBounceColor`, the manifest's
	// lower-hemisphere colour times its own `0.14` factor). Multiplying it by `SkyScale` a second time was
	// the double-scale: the downward hemisphere of the indirect bake came out at `SkyIntensity` times the
	// value the scene published, so every upward-facing card received a sky-strength ground term.
	Dome.GroundColor    = Environment.GroundBounceColor;
	Dome.SunDirection   = Environment.SunDirection.Normalized();
	// The sun stays OUT of the SH (`SkyDomeGradient` never reads these two), but the `TextureCube` bake
	// uses `SkyDomeRadiance`, which does -- and a radiance probe without a sun disc is a probe a mirror
	// would resolve as a flat sky. Both values follow the scene's own sun so the two agree.
	Dome.SunDiskColor     = Environment.SunColor;
	Dome.SunDiskIntensity = (std::max)(Environment.SunIntensity, 0.0f) * SkyScale;
	Dome.SunDiskSharpness = 64.0f;
	return Dome;
}

/// @brief The linear radiance scale of the current sky (`max(SkyIntensity, 0)`).
[[nodiscard]] float GiSkyScale(const Maho::FRenderSceneEnvironment& Environment) noexcept
{
	return (std::max)(Environment.SkyIntensity, 0.0f);
}

} // namespace

void FSceneRendererModule::BuildSurfaceCacheGiBoxMesh(const Maho::FNanoMeshAsset& Asset, bool& bOutValid)
{
	// The card capture rasterises TRIANGLES, and a converted level's static geometry may be a NanoMesh
	// asset with tens of thousands of clusters -- far too much to re-rasterise per card. The plan's own
	// contract for this channel is "the object's BOUNDING BOX and its representative colour", so the
	// capture mesh is the object-space AABB as six quads: exact for the box-shaped architecture a
	// converted UE level is made of, and bounded at 12 triangles whatever the source mesh is.
	GiBoxPositions.clear();
	GiBoxNormals.clear();
	GiBoxIndices.clear();

	Maho::FVec3 Center{ 0.0f, 0.0f, 0.0f };
	float       Radius = 1.0f;
	if (Asset.IsValid() && Asset.TotalBounds.Radius > 1.0e-4f)
	{
		Center = Asset.TotalBounds.Center;
		Radius = Asset.TotalBounds.Radius;
	}
	const Maho::FVec3 Half{ Radius, Radius, Radius };
	const Maho::FVec3 Low{ Center.X - Half.X, Center.Y - Half.Y, Center.Z - Half.Z };
	const Maho::FVec3 High{ Center.X + Half.X, Center.Y + Half.Y, Center.Z + Half.Z };

	struct FFace
	{
		Maho::FVec3  Normal;
		Maho::FVec3  AxisU;
		Maho::FVec3  AxisV;
		float        Sign;
	};
	const FFace Faces[6] = {
		{ { 1.0f, 0.0f, 0.0f }, { 0.0f, 0.0f, -1.0f }, { 0.0f, 1.0f, 0.0f }, 1.0f },
		{ { -1.0f, 0.0f, 0.0f }, { 0.0f, 0.0f, 1.0f }, { 0.0f, 1.0f, 0.0f }, 1.0f },
		{ { 0.0f, 1.0f, 0.0f }, { 1.0f, 0.0f, 0.0f }, { 0.0f, 0.0f, -1.0f }, 1.0f },
		{ { 0.0f, -1.0f, 0.0f }, { 1.0f, 0.0f, 0.0f }, { 0.0f, 0.0f, 1.0f }, 1.0f },
		{ { 0.0f, 0.0f, 1.0f }, { 1.0f, 0.0f, 0.0f }, { 0.0f, 1.0f, 0.0f }, 1.0f },
		{ { 0.0f, 0.0f, -1.0f }, { -1.0f, 0.0f, 0.0f }, { 0.0f, 1.0f, 0.0f }, 1.0f },
	};

	for (const FFace& Face : Faces)
	{
		const std::uint32_t Base = static_cast<std::uint32_t>(GiBoxPositions.size());
		const Maho::FVec3   FaceCenter{
			Center.X + Face.Normal.X * Half.X, Center.Y + Face.Normal.Y * Half.Y,
			Center.Z + Face.Normal.Z * Half.Z };
		const Maho::FVec3 Corners[4] = {
			{ FaceCenter.X - Face.AxisU.X * Half.X - Face.AxisV.X * Half.Y,
				FaceCenter.Y - Face.AxisU.Y * Half.X - Face.AxisV.Y * Half.Y,
				FaceCenter.Z - Face.AxisU.Z * Half.X - Face.AxisV.Z * Half.Y },
			{ FaceCenter.X + Face.AxisU.X * Half.X - Face.AxisV.X * Half.Y,
				FaceCenter.Y + Face.AxisU.Y * Half.X - Face.AxisV.Y * Half.Y,
				FaceCenter.Z + Face.AxisU.Z * Half.X - Face.AxisV.Z * Half.Y },
			{ FaceCenter.X + Face.AxisU.X * Half.X + Face.AxisV.X * Half.Y,
				FaceCenter.Y + Face.AxisU.Y * Half.X + Face.AxisV.Y * Half.Y,
				FaceCenter.Z + Face.AxisU.Z * Half.X + Face.AxisV.Z * Half.Y },
			{ FaceCenter.X - Face.AxisU.X * Half.X + Face.AxisV.X * Half.Y,
				FaceCenter.Y - Face.AxisU.Y * Half.X + Face.AxisV.Y * Half.Y,
				FaceCenter.Z - Face.AxisU.Z * Half.X + Face.AxisV.Z * Half.Y },
		};
		for (const Maho::FVec3& Corner : Corners)
		{
			GiBoxPositions.push_back(Corner);
			GiBoxNormals.push_back(Face.Normal);
		}
		// The winding the box's OUTWARD face needs (the capture's facing test derives the geometric normal
		// from it, which is what keeps a box card's depth the front-most surface).
		GiBoxIndices.push_back(Base + 0u);
		GiBoxIndices.push_back(Base + 1u);
		GiBoxIndices.push_back(Base + 2u);
		GiBoxIndices.push_back(Base + 0u);
		GiBoxIndices.push_back(Base + 2u);
		GiBoxIndices.push_back(Base + 3u);
	}
	(void)Low;
	(void)High;
	bOutValid = !GiBoxPositions.empty();
}

void FSceneRendererModule::SyncSurfaceCacheGiObjects(const Maho::FRenderSceneSnapshot& Snapshot)
{
	if (SurfaceCache == nullptr || !SurfaceCache->IsInitialized())
	{
		return;
	}
	const Maho::IRenderKitService* const Kit = Maho::GetRenderKit();
	if (Kit == nullptr)
	{
		return;
	}

	const Maho::FVec3 CameraPosition = Snapshot.Camera.Position;

	// ── PASS 1: refresh the objects already registered ───────────────────────────────────────────
	//
	// The incremental half is unchanged: a static frame costs one transform comparison per registered
	// object, and a moved / rotated / scaled instance costs ONE record rewrite per card (never a capture).
	for (const Maho::FRenderPrimitive& Primitive : Snapshot.Primitives)
	{
		FGiObject* Existing = nullptr;
		for (FGiObject& Candidate : GiObjects)
		{
			if (Candidate.EntityIndex == Primitive.EntityIndex)
			{
				Existing = &Candidate;
				break;
			}
		}
		if (Existing == nullptr)
		{
			continue;
		}
		if (Existing->MeshId != Primitive.MeshId)
		{
			// A different mesh on the same entity: the old card set describes geometry that is no longer
			// there, so it is withdrawn instead of being lit as a ghost.
			(void)SurfaceCache->UnregisterObject(Existing->ObjectId);
			GiObjects.erase(GiObjects.begin() + (Existing - GiObjects.data()));
			continue;
		}
		if (!SameMatrix(Existing->LastMatrix, Primitive.ObjectMatrix))
		{
			(void)SurfaceCache->UpdateObjectTransform(Existing->ObjectId, Primitive.ObjectMatrix);
			Existing->LastMatrix = Primitive.ObjectMatrix;
		}
	}

	// ── PASS 2: choose this frame's NEW cards -- FRUSTUM first, then VOLUME x DISTANCE ─────────────
	//
	// Ordering by component index was the defect on a converted UE level: the slots went to whatever
	// happened to be first (often a backdrop or something behind the camera) while the architecture the
	// camera actually looks at got no indirect light at all. Ranking by raw distance fixed that for ten
	// slots, but it is the wrong priority once there are more slots: the NEAREST object in a factory hall
	// is usually a crate or a pipe, while the indirect light the room needs comes from its WALLS, its
	// FLOOR and the big machinery -- i.e. from the objects that subtend the most solid angle.
	//
	// Gap #2 / 2.2 therefore ranks by the APPARENT SIZE of the object's bounds:
	//
	//     score = (bounding-sphere radius)^2 / max(distance, 1 m)
	//
	// which is proportional to the solid angle the object subtends from the camera, times the surface
	// that can bounce light back (`r^2`). It is the same quantity a GI solver would rank a card set by,
	// and it is O(1) per candidate. The FRUSTUM is applied as a strong preference rather than a hard
	// gate: an object the camera is looking at scores `1.0`, anything behind it `0.15` -- because a
	// corridor's bounce arrives from geometry that is just outside the near plane, and a hard frustum
	// test would make the indirect light pop the moment the camera turns.
	const std::size_t FreeSlots = (GiObjects.size() < KMaxGiObjects)
		? (KMaxGiObjects - GiObjects.size()) : 0u;

	// The view frustum, extracted from the SAME unjittered projection the geometry pass culls with, so
	// "inside the frustum" means the same thing to this selection and to the cull.
	Maho::FVec4 CameraFrustum[Maho::KGPUDrivenFrustumPlaneCount]{};
	{
		const Maho::FRenderCamera& Camera = Snapshot.Camera;
		const float Aspect = 1.0f; // a bounds test does not need the exact aspect: the planes admit the
								   // full square, which is the conservative direction
		const Maho::FMat4 Projection =
			Maho::FMat4::Perspective(Camera.FovYRadians, Aspect, Camera.NearZ, Camera.FarZ);
		ExtractFrustumPlanes(Projection * Camera.ViewMatrix, CameraFrustum);
	}

	struct FCandidate
	{
		const Maho::FRenderPrimitive* Primitive = nullptr;
		Maho::FVec3                   BoundsMin{};
		Maho::FVec3                   BoundsMax{};
		float                         DistanceSq = 0.0f;
		float                         Score      = 0.0f;
	};

	std::vector<FCandidate> Candidates;
	Candidates.reserve(FreeSlots);

	const auto IsGiCardCandidate = [](const Maho::FRenderPrimitive& Primitive) noexcept
	{
		// Only STATIC geometry: a blended primitive, or one whose material is unlit (a sky card, an FX
		// quad), contributes no bounce worth a card. Gap #1 / 1.1: `Unlit` is `5` now (`3` became
		// `WaterOptical`), and a GLASS surface (`4`) is excluded too -- a pane's cards would light the room with
		// its own reflection.
		return (Primitive.BaseColor.W >= KAlphaBlendThreshold) && (BucketForBlendMode(Primitive.BlendModeType) == 0u)
			&& (Primitive.ShadingModelType != 5u) && (Primitive.ShadingModelType != 4u);
	};

	const auto ObjectBounds = [Kit](const Maho::FRenderPrimitive& Primitive, Maho::FVec3& OutMin,
		Maho::FVec3& OutMax) noexcept
	{
		// A BUILT-IN mesh (`EBuiltinMesh::Cube` / `Sphere` / `Plane`) has no `.masset` and therefore no CPU
		// mirror: its geometry IS the renderer's own UNIT mesh and the transform carries the size, so its
		// object-space bounds are the unit box. That is not a basis-less fallback -- it is the real
		// object-space extent of every built-in primitive, which is exactly what the card projection needs.
		OutMin = Maho::FVec3{ -0.5f, -0.5f, -0.5f };
		OutMax = Maho::FVec3{ 0.5f, 0.5f, 0.5f };
		const std::shared_ptr<const Maho::FNanoMeshAsset> Asset = Kit->GetMeshNanoAsset(Primitive.MeshId);
		if (Asset && Asset->IsValid() && Asset->TotalBounds.Radius > 1.0e-4f)
		{
			const float Radius = Asset->TotalBounds.Radius;
			OutMin = Maho::FVec3{ Asset->TotalBounds.Center.X - Radius,
				Asset->TotalBounds.Center.Y - Radius, Asset->TotalBounds.Center.Z - Radius };
			OutMax = Maho::FVec3{ Asset->TotalBounds.Center.X + Radius,
				Asset->TotalBounds.Center.Y + Radius, Asset->TotalBounds.Center.Z + Radius };
		}
	};

	const auto WorldScale = [](const Maho::FMat4& Matrix) noexcept
	{
		const auto ColumnLength = [&Matrix](std::uint32_t Column) noexcept
		{
			const float X = Matrix.At(0u, Column);
			const float Y = Matrix.At(1u, Column);
			const float Z = Matrix.At(2u, Column);
			return std::sqrt(X * X + Y * Y + Z * Z);
		};
		return (std::max)(ColumnLength(0u), (std::max)(ColumnLength(1u), ColumnLength(2u)));
	};

	const auto Consider = [&](const Maho::FRenderPrimitive& Primitive, bool bApplySizeFilter)
	{
		if (!IsGiCardCandidate(Primitive))
		{
			return;
		}
		for (const FGiObject& Registered : GiObjects)
		{
			if (Registered.EntityIndex == Primitive.EntityIndex)
			{
				return; // PASS 1 already refreshed it
			}
		}
		Maho::FVec3 BoundsMin{};
		Maho::FVec3 BoundsMax{};
		ObjectBounds(Primitive, BoundsMin, BoundsMax);
		const float Radius = WorldScale(Primitive.ObjectMatrix)
			* (0.5f * (BoundsMax - BoundsMin).Length());
		if (bApplySizeFilter && ((Radius > KMaxGiCardRadius) || (Radius < KMinGiCardRadius)))
		{
			return;
		}
		const Maho::FVec4 WorldCenter = Primitive.ObjectMatrix * Maho::FVec4{
			(BoundsMin.X + BoundsMax.X) * 0.5f, (BoundsMin.Y + BoundsMax.Y) * 0.5f,
			(BoundsMin.Z + BoundsMax.Z) * 0.5f, 1.0f };
		const Maho::FVec3 Center{ WorldCenter.X, WorldCenter.Y, WorldCenter.Z };
		const float DistanceSq = (Center - CameraPosition).LengthSq();
		// The bounds' own radius (the sphere the cards are projected from), which is what subtends.
		const float BoundRadius = 0.5f * (BoundsMax - BoundsMin).Length() * WorldScale(Primitive.ObjectMatrix);
		const float Distance = (std::max)(std::sqrt(DistanceSq), 1.0f);
		// `r^2 / d`: apparent solid angle times the bouncing area. A clamps-free monotone score, so two
		// objects at different distances compare by what the camera actually receives from them.
		float Score = (BoundRadius * BoundRadius) / Distance;
		// FRUSTUM as a preference: an object the camera looks at keeps its full score, anything outside
		// is damped (never excluded -- a corridor is lit by walls the near plane just clipped).
		bool bInFrustum = true;
		for (const Maho::FVec4& Plane : CameraFrustum)
		{
			if ((Plane.X * Center.X + Plane.Y * Center.Y + Plane.Z * Center.Z + Plane.W) < -BoundRadius)
			{
				bInFrustum = false;
				break;
			}
		}
		if (!bInFrustum)
		{
			Score *= 0.15f;
		}
		const FCandidate Entry{ &Primitive, BoundsMin, BoundsMax, DistanceSq, Score };
		if (Candidates.size() < FreeSlots)
		{
			Candidates.push_back(Entry);
		}
		else if (Score <= Candidates.back().Score)
		{
			return; // smaller apparent size than every slot this frame: it buys nothing
		}
		else
		{
			Candidates.back() = Entry;
		}
		// Keep the shortlist ASCENDING by score: at most `KMaxGiObjects` entries, so a bubble pass is the
		// entire algorithm and the whole selection stays O(primitives x KMaxGiObjects) with no allocation
		// churn.
		for (std::size_t Index = Candidates.size(); Index > 1u; --Index)
		{
			if (Candidates[Index - 1u].Score < Candidates[Index - 2u].Score)
			{
				const FCandidate Temp  = Candidates[Index - 1u];
				Candidates[Index - 1u] = Candidates[Index - 2u];
				Candidates[Index - 2u] = Temp;
			}
			else
			{
				break;
			}
		}
	};

	if (FreeSlots > 0u)
	{
		for (const Maho::FRenderPrimitive& Primitive : Snapshot.Primitives)
		{
			Consider(Primitive, /*bApplySizeFilter=*/true);
		}
		if (Candidates.empty() && GiObjects.empty())
		{
			// A scene made only of sky spheres / shards still deserves an indirect channel: the size window
			// is a PREFERENCE, never a correctness gate, and a silently empty card table would disable the
			// whole GI variant for that level.
			for (const Maho::FRenderPrimitive& Primitive : Snapshot.Primitives)
			{
				Consider(Primitive, /*bApplySizeFilter=*/false);
			}
		}
	}

	// ── PASS 3: register the chosen objects (cards + the CPU G-Buffer capture) ────────────────────
	const auto RegisterCandidate = [&](const FCandidate& Candidate)
	{
		if (GiObjects.size() >= KMaxGiObjects)
		{
			return;
		}
		const Maho::FRenderPrimitive& Primitive = *Candidate.Primitive;
		const Maho::FVec3             BoundsMin = Candidate.BoundsMin;
		const Maho::FVec3             BoundsMax = Candidate.BoundsMax;
		const Maho::FVec3 BaseColor{ Primitive.BaseColor.X, Primitive.BaseColor.Y, Primitive.BaseColor.Z };

		{
			// The capture mesh is the SAME box the cards are projected from, so the card's G-Buffer depth
			// and its projected footprint describe one surface.
			Maho::FNanoMeshAsset BoxAsset;
			BoxAsset.TotalBounds.Center = Maho::FVec3{ (BoundsMin.X + BoundsMax.X) * 0.5f,
				(BoundsMin.Y + BoundsMax.Y) * 0.5f, (BoundsMin.Z + BoundsMax.Z) * 0.5f };
			BoxAsset.TotalBounds.Radius = 0.5f * (BoundsMax - BoundsMin).Length();
			bool bBoxValid = false;
			BuildSurfaceCacheGiBoxMesh(BoxAsset, bBoxValid);
			if (!bBoxValid)
			{
				return;
			}
		}

		Maho::FMeshCardBuildDesc CardBuild{};
		// EMPTY `Indices` == "no triangles": the closed-box AABB fallback, which is the documented
		// bounds-only projection (six cards for a box, the direction test done on the AABB faces).
		CardBuild.LocalBoundsMin  = BoundsMin;
		CardBuild.LocalBoundsMax  = BoundsMax;
		CardBuild.MaxResolution   = GiCardResolution;
		CardBuild.MinFacingArea   = 0.0f;
		CardBuild.DebugName       = "SceneRenderer.SurfaceCacheGi";
		std::vector<Maho::FMeshCardDesc> Cards;
		if (!SurfaceCache->BuildMeshCards(CardBuild, Cards) || Cards.empty())
		{
			return;
		}

		Maho::FSurfaceCacheObjectDesc ObjectDesc;
		ObjectDesc.Cards          = Cards;
		ObjectDesc.BaseColor      = BaseColor;
		ObjectDesc.LocalToWorld   = Primitive.ObjectMatrix;
		ObjectDesc.DebugName      = "SceneRenderer.SurfaceCacheGi";
		// ── Gap #1 / 1.3: the REAL engine material instance of this object ────────────────────────────
		//
		// `FSurfaceCacheObjectDesc` has carried `{MaterialInstanceIndex, Generation}` since SC-08, and until now
		// NOTHING ever filled it: the surface cache's `SurfaceCacheCapture` pass therefore always fell through
		// to its CPU software rasteriser (`Instance.IsValid()` was always false), which is why the hardware
		// capture was documented as "armed but unexercised".
		//
		// The pair comes straight from the primitive's packed `PrimaryMaterialInstanceId` (a `uint32` this
		// feature does not have to re-derive), so the value the capture pass resolves is the SAME handle the
		// material service handed the importer. `Generation == 0` keeps the CPU path, i.e. exactly the
		// pre-Gap-#1 behaviour for a world whose materials never went through `IMaterialService`.
		ObjectDesc.MaterialInstanceIndex      = Primitive.PrimaryMaterialInstanceId & 0xFFFFu;
		ObjectDesc.MaterialInstanceGeneration = Primitive.PrimaryMaterialInstanceId >> 16u;
		// Gap #1 / 1.2: a two-sided object needs cards on BOTH facings, or its indirect light is half missing.
		ObjectDesc.bMostlyTwoSided = Primitive.bTwoSided;
		Maho::FSurfaceCacheObject Object;
		if (!SurfaceCache->RegisterObject(ObjectDesc, Object))
		{
			return;
		}

		FGiObject Entry;
		Entry.EntityIndex = Primitive.EntityIndex;
		Entry.MeshId      = Primitive.MeshId;
		Entry.ObjectId    = Object.ObjectId;
		Entry.LastMatrix  = Primitive.ObjectMatrix;
		Entry.BaseColor   = BaseColor;
		Entry.CardCount   = static_cast<std::uint32_t>(Object.Cards.size());
		Entry.LocalBoundsMin = BoundsMin;
		Entry.LocalBoundsMax = BoundsMax;
		Entry.Registered  = Object;
		GiObjects.push_back(std::move(Entry));

		// The static G-Buffer is captured on the CPU right here (a software rasterisation of the box into
		// each card) and uploaded by this frame's pass: no readback, no blocking upload, no per-frame cost.
		const std::size_t ObjectSlot = GiObjects.size() - 1u;
		for (std::uint32_t CardIndex = 0; CardIndex < GiObjects[ObjectSlot].CardCount; ++CardIndex)
		{
			Maho::FMeshCardGBufferDesc Capture;
			Capture.Positions = std::span<const Maho::FVec3>(GiBoxPositions.data(), GiBoxPositions.size());
			Capture.Normals   = std::span<const Maho::FVec3>(GiBoxNormals.data(), GiBoxNormals.size());
			Capture.Indices   = std::span<const std::uint32_t>(GiBoxIndices.data(), GiBoxIndices.size());
			Capture.Card      = GiObjects[ObjectSlot].Registered.Cards[CardIndex];
			Capture.BaseColor = BaseColor;
			Maho::FMeshCardGBuffer Buffer;
			if (!SurfaceCache->CaptureCardGBuffer(Capture, Buffer) || !Buffer.IsValid())
			{
				continue;
			}
			GiPendingUploads.push_back(FGiPendingUpload{ static_cast<std::uint32_t>(ObjectSlot),
				CardIndex });
			GiPendingBuffers.push_back(std::move(Buffer));
		}
		GiObjects[ObjectSlot].bUploadQueued = !GiPendingUploads.empty();
	};

	// ── PASS 3b: register at most `KMaxGiObjectRegistrationsPerFrame` of them ─────────────────────
	//
	// The candidates are ASCENDING by score (PASS 2 kept the shortlist that way), so walking BACKWARDS
	// registers the largest-apparent-size object first. The per-frame cap is what keeps one frame inside
	// the cache's staging guarantee: eight objects x six cards is 48 uploads, under the 64-card budget a
	// staging slot is sized for, and a 64-object scene is therefore fully registered by frame eight --
	// before the acceptance run's frame 25.
	std::uint32_t RegisteredThisFrame = 0u;
	for (auto Iterator = Candidates.rbegin(); Iterator != Candidates.rend(); ++Iterator)
	{
		if (RegisteredThisFrame >= KMaxGiObjectRegistrationsPerFrame)
		{
			break;
		}
		const std::size_t Before = GiObjects.size();
		RegisterCandidate(*Iterator);
		if (GiObjects.size() > Before)
		{
			++RegisteredThisFrame;
		}
	}
}

void FSceneRendererModule::RecordSurfaceCacheGiUploads(Maho::IRDGBuilder& RDG)
{
	if (SurfaceCache == nullptr || GiPendingUploads.empty() || RHI == nullptr)
	{
		return;
	}
	const Maho::FSurfaceCacheConfig Config = SurfaceCache->GetConfig();
	Maho::FRHITextureDesc AlbedoDesc{};
	AlbedoDesc.Width     = Config.AtlasSize;
	AlbedoDesc.Height    = Config.AtlasSize;
	AlbedoDesc.Format    = Maho::ERHIFormat::R8G8B8A8_UNorm;
	AlbedoDesc.Usage     = Maho::ERHITextureUsage::Sampled | Maho::ERHITextureUsage::Storage
		| Maho::ERHITextureUsage::TransferDst;
	Maho::FRHITextureDesc DepthDesc = AlbedoDesc;
	DepthDesc.Format = (Config.CaptureEncoding == Maho::ESurfaceCacheCaptureEncodingType::SqrtAlbedo)
		? Maho::ERHIFormat::R16_SFloat : Maho::ERHIFormat::R8_UNorm;

	// Imported so the RDG ORDERS this transfer against `SurfaceCache.Relight`'s reads of the same three
	// images (two passes on worker threads writing / reading one atlas without an edge is a race the
	// validation layer cannot see but the picture shows). The layout transitions themselves are the
	// cache's own `UploadCardGBuffer`, which tracks the real state and leaves each atlas `ShaderRead`.
	const Maho::FRDGTextureHandle AlbedoGraph = RDG.ImportExternalTexture("SurfaceCache.Albedo",
		SurfaceCache->GetAlbedoAtlas(), AlbedoDesc, Maho::ERHITextureState::ShaderRead);
	const Maho::FRDGTextureHandle NormalGraph = RDG.ImportExternalTexture("SurfaceCache.Normal",
		SurfaceCache->GetNormalAtlas(), AlbedoDesc, Maho::ERHITextureState::ShaderRead);
	const Maho::FRDGTextureHandle DepthGraph = RDG.ImportExternalTexture("SurfaceCache.Depth",
		SurfaceCache->GetDepthAtlas(), DepthDesc, Maho::ERHITextureState::ShaderRead);
	if (!AlbedoGraph.IsValid() || !NormalGraph.IsValid() || !DepthGraph.IsValid())
	{
		GiPendingUploads.clear();
		GiPendingBuffers.clear();
		return;
	}

	(void)RDG.AddPass("SceneRenderer.SurfaceCacheCards",
		[AlbedoGraph, NormalGraph, DepthGraph](Maho::IRDGPassBuilder& Pass) -> Maho::FRDGExecuteFn
		{
			Pass.WriteTexture(AlbedoGraph, Maho::ERHITextureState::ShaderRead);
			Pass.WriteTexture(NormalGraph, Maho::ERHITextureState::ShaderRead);
			Pass.WriteTexture(DepthGraph, Maho::ERHITextureState::ShaderRead);
			return [](const Maho::FRDGPassContext&) {};
		});

	// The uploads run in ONE pass, in registration order, with the buffers captured BY VALUE: the pending
	// lists are cleared on the frame thread as soon as the pass has been recorded.
	const std::vector<FGiPendingUpload> Uploads = GiPendingUploads;
	std::vector<Maho::FSurfaceCacheObject>       Objects;
	std::vector<Maho::FMeshCardGBuffer>          Buffers = GiPendingBuffers;
	Objects.reserve(Uploads.size());
	for (const FGiPendingUpload& Upload : Uploads)
	{
		Objects.push_back(GiObjects[Upload.ObjectSlot].Registered);
	}
	Maho::ISurfaceCacheService* const Cache = SurfaceCache;
	Maho::IRHI* const                Rhi   = RHI;
	(void)RDG.AddPass("SceneRenderer.SurfaceCacheUpload",
		[Cache, Rhi, Uploads, Objects, Buffers](Maho::IRDGPassBuilder&) -> Maho::FRDGExecuteFn
		{
			return [Cache, Rhi, Uploads, Objects, Buffers](const Maho::FRDGPassContext& Context)
			{
				if (Cache == nullptr || Rhi == nullptr)
				{
					return;
				}
				for (std::size_t Index = 0; Index < Uploads.size(); ++Index)
				{
					if (Uploads[Index].ObjectSlot >= Objects.size() || Index >= Buffers.size())
					{
						continue;
					}
					(void)Cache->UploadCardGBuffer(*Rhi, Objects[Uploads[Index].ObjectSlot],
						Uploads[Index].CardIndex, Buffers[Index], Context.CommandList);
				}
			};
		});

	for (const FGiPendingUpload& Upload : Uploads)
	{
		if (Upload.ObjectSlot < GiObjects.size())
		{
			GiObjects[Upload.ObjectSlot].bUploaded = true;
		}
	}
	GiPendingUploads.clear();
	GiPendingBuffers.clear();
}

void FSceneRendererModule::RecordSurfaceCacheSkyBake(Maho::IRDGBuilder& RDG,
	const Maho::FRenderSceneEnvironment& Environment)
{
	if (SurfaceCache == nullptr || RHI == nullptr || !SurfaceCache->IsInitialized())
	{
		return;
	}
	// Retry until the cache really holds a bake: a first-frame failure (a device that was not ready, a
	// `SkyCube` allocation that failed) must not leave the cards on the flat hemisphere constant for the
	// rest of the process. `SkyBakes` is the service's own counter, so this observes the REAL bake rather
	// than this module's intention.
	if (!bGiSkyCubeBakePending && SurfaceCache->GetStats().SkyBakes > 0u)
	{
		return;
	}
	bGiSkyCubeBakePending = false;

	// The dome is built HERE (frame thread) and captured BY VALUE: the execute body records GPU work only,
	// exactly like the card-upload pass beside it.
	Maho::FSurfaceCacheSkyDesc SkyDesc;
	SkyDesc.Params       = MakeGiSkyDome(Environment, GiSkyScale(Environment));
	// The dome already carries the physical radiance, so the SH is not scaled a second time.
	SkyDesc.AmbientScale = 1.0f;

	Maho::ISurfaceCacheService* const Cache = SurfaceCache;
	Maho::IRHI* const                Rhi   = RHI;
	(void)RDG.AddPass("SceneRenderer.SurfaceCacheSkyBake",
		[Cache, Rhi, SkyDesc](Maho::IRDGPassBuilder&) -> Maho::FRDGExecuteFn
		{
			return [Cache, Rhi, SkyDesc](const Maho::FRDGPassContext& Context)
			{
				if (Cache == nullptr || Rhi == nullptr)
				{
					return;
				}
				// The service documents exactly this call shape: it records the six face copies + the mip
				// chain into the CALLER's list and never waits for the device. The `OutSh` it returns is the
				// cache's own tensor (the one `ResolveSkySh` hands to the relight uniform), i.e. the cards'
				// ambient really is the L2 irradiance of this dome from the next frame on.
				Maho::FSkySh9 BakedSh;
				(void)Cache->BakeSkyCubeAndSH(SkyDesc, *Rhi, Context.CommandList, BakedSh);
			};
		});
}

void FSceneRendererModule::BakeSurfaceCacheSkySh(const Maho::FRenderSceneEnvironment& Environment)
{
	// THE BAKE: the sunless ANALYTIC dome of the engine's own sky model, projected onto the nine L2 basis
	// functions with a deterministic Fibonacci quadrature. `SkyDomeGradient` is the SAME function the
	// SurfaceCache relight evaluates, so the ambient the cards receive and the ambient the main view
	// receives can never disagree about what the sky is; the sun stays OUT of the SH because it is the
	// analytic DIRECT term of both paths (folding it in would double-count it).
	Maho::FSkyDomeParams Dome{};
	// The RADIANCE scale: `SkyColor * SkyIntensity` is the sky's linear radiance, and the dome's own
	// colours are already in [0, 1] proportions of it. `MakeGiSkyDome` scales the colours, so the
	// quadrature below integrates the same physical radiance the cache's `TextureCube` is baked with.
	const float SkyScale = GiSkyScale(Environment);
	Dome                 = MakeGiSkyDome(Environment, SkyScale);

	constexpr int KSamples = 256;
	Maho::FSkySh9 Sh{};
	const float GoldenAngle = Maho::KPi * (3.0f - std::sqrt(5.0f));
	const float Weight = 4.0f * Maho::KPi / static_cast<float>(KSamples);
	for (int Sample = 0; Sample < KSamples; ++Sample)
	{
		// The Fibonacci sphere: uniform AREA, so the quadrature weight is the constant `4 pi / N`.
		const float T = (static_cast<float>(Sample) + 0.5f) / static_cast<float>(KSamples);
		const float Y = 1.0f - 2.0f * T;
		const float R = std::sqrt((std::max)(0.0f, 1.0f - Y * Y));
		const float Phi = GoldenAngle * static_cast<float>(Sample);
		const Maho::FVec3 Direction{ R * std::cos(Phi), Y, R * std::sin(Phi) };

		// The dome ALREADY carries `SkyIntensity` (it is the physical radiance), so the quadrature must not
		// apply it a second time -- a doubled scale is a sky four times too bright in the indirect term.
		const Maho::FVec3 Radiance = Maho::SkyDomeGradient(Dome, Direction);
		float             Basis[9] = {};
		Maho::Sh9EvaluateBasis(Direction, Basis);
		for (int Index = 0; Index < 9; ++Index)
		{
			const float Scale = Basis[Index] * Weight;
			Sh.Coefficient[Index][0] += Radiance.X * Scale;
			Sh.Coefficient[Index][1] += Radiance.Y * Scale;
			Sh.Coefficient[Index][2] += Radiance.Z * Scale;
		}
	}
	GiSkySh        = Sh;
	bGiSkyShDirty  = false;
}

bool FSceneRendererModule::EnsureVoxelSdfInitialized()
{
	// Re-probed every call: a hot-plugged / hot-unplugged DLL is picked up with no cached pointer (the
	// same rule `DriveSurfaceCacheGi` follows for `SurfaceCache` itself).
	VoxelSdf = Maho::GetVoxelSDF();
	if (VoxelSdf == nullptr)
	{
		return false;
	}
	if (VoxelSdf->IsInitialized())
	{
		return true;
	}
	// The plugin's documented industrial defaults: four nested cascades (`16 / 64 / 256 / 1024 m`), a
	// `0.25 m` voxel, an `8^3` brick pool and the L1 compose loop ON (that loop is what folds the
	// instances this feature registers into the field). Sizing it from the scene would be a second
	// calibration nobody owns; the camera-centred ring is what adapts the extent instead.
	const Maho::FVoxelSdfConfig Config{};
	if (!VoxelSdf->Initialize(Config))
	{
		if (!bVoxelSdfLogged)
		{
			bVoxelSdfLogged = true;
			MAHO_LOG_WARN("SceneRenderer",
				"the VoxelSDF service refused to initialize on this device: the card relight keeps its "
				"'no SDF occlusion' path (every shadow factor 1.0)");
		}
		return false;
	}
	bOwnedVoxelSdfInit = true;
	const Maho::FVoxelSdfConfig Live = VoxelSdf->GetConfig();
	if (!bVoxelSdfLogged)
	{
		bVoxelSdfLogged = true;
		MAHO_LOG_INFO("SceneRenderer",
			"VoxelSDF global distance field armed for SurfaceCache occlusion ({} cascade(s) at {}^3, "
			"voxel {:.3f} m, max distance {:.2f} m, L1 compose {}); this feature OWNS the service and "
			"releases it before the device goes away",
			Live.ClipmapCascadeCount, Live.ClipmapResolution, static_cast<double>(Live.VoxelSize),
			static_cast<double>(Live.MaxDistance), Live.bEnableGpuCompose ? "on" : "off");
	}
	return true;
}

void FSceneRendererModule::SyncVoxelSdfInstances(const Maho::FVec3& CameraPosition)
{
	if (VoxelSdf == nullptr || !VoxelSdf->IsInitialized())
	{
		return;
	}

	// ── 1) The ONE shared block every box-shaped occluder composes from ─────────────────────────────
	//
	// A unit cube (`+/-0.5`) baked once at `16^3`: the compose kernel transforms the block through each
	// instance's `LocalToWorld`, so a unit cube scaled by the object's own AABB IS that object's oriented
	// box to the field's resolution. `KVoxelSdfMaxInstances` (256) instances share this single arena
	// slot, which is what keeps the 64 MiB asset arena untouched by a 64-object scene.
	if (SdfUnitCubeAssetId == Maho::KSdfInvalidAssetId)
	{
		const Maho::FVec3 CubeCorners[8] = {
			{ -0.5f, -0.5f, -0.5f }, { 0.5f, -0.5f, -0.5f }, { 0.5f, 0.5f, -0.5f },
			{ -0.5f, 0.5f, -0.5f }, { -0.5f, -0.5f, 0.5f }, { 0.5f, -0.5f, 0.5f },
			{ 0.5f, 0.5f, 0.5f }, { -0.5f, 0.5f, 0.5f },
		};
		const std::uint32_t CubeQuads[6][4] = {
			{ 0, 1, 2, 3 }, { 4, 5, 6, 7 }, { 0, 1, 5, 4 },
			{ 3, 2, 6, 7 }, { 0, 3, 7, 4 }, { 1, 2, 6, 5 },
		};
		std::vector<std::uint32_t> CubeIndices;
		CubeIndices.reserve(36);
		for (const auto& Quad : CubeQuads)
		{
			const std::uint32_t Order[6] = { Quad[0], Quad[1], Quad[2], Quad[0], Quad[2], Quad[3] };
			for (const std::uint32_t Index : Order)
			{
				CubeIndices.push_back(Index);
			}
		}
		Maho::FMeshSdfInput Input{};
		Input.Positions = std::span<const Maho::FVec3>(CubeCorners, 8);
		Input.Indices   = std::span<const std::uint32_t>(CubeIndices.data(), CubeIndices.size());
		// A closed solid needs no margin: the block's own bounds are the box, and a margin would compose
		// the field a few centimetres outside the occluder (a soft, wrong edge on every wall).
		Input.BoundsMargin = 0.0f;
		Input.DebugName    = "SceneRenderer.SurfaceCacheGi.Occluder";
		Maho::FMeshSdfAsset CubeAsset;
		if (VoxelSdf->BakeMeshSdf(Input, CubeAsset) && CubeAsset.IsValid())
		{
			SdfUnitCubeAssetId = VoxelSdf->RegisterSdfAsset(CubeAsset);
			if (SdfUnitCubeAssetId == Maho::KSdfInvalidAssetId)
			{
				MAHO_LOG_WARN("SceneRenderer",
					"the VoxelSDF asset arena refused the occluder block: the clipmap stays an empty field");
			}
		}
	}

	// ── 2) Advance the toroidal ring so cascade 0 is centred on the camera ──────────────────────────
	//
	// Only when the camera really moved: `UpdateClipmapCenter` is cheap for a still camera but it is not
	// free (it re-derives the want set and can re-anchor on a teleport), and a static benchmark frame
	// must not pay for it. The FIRST call is what makes the cascade sampleable at all, so it always runs.
	if (!bVoxelSdfCameraValid
		|| (CameraPosition - VoxelSdfLastCamera).LengthSq() > 1.0e-4f)
	{
		(void)VoxelSdf->UpdateClipmapCenter(CameraPosition);
		VoxelSdfLastCamera   = CameraPosition;
		bVoxelSdfCameraValid = true;
	}

	// ── 3) Publish one instance per GI object that does not have one yet ────────────────────────────
	//
	// The registration is BUDGETED by the mechanism (`KVoxelSdfMaxInstances == 256`) and there is no
	// unregister entry point, so this is bounded twice: by the GI object ceiling itself and by the
	// plugin's own cap (a `false` return stops the loop for the rest of the process and says so once).
	for (FGiObject& Object : GiObjects)
	{
		if (Object.bSdfInstanceRegistered)
		{
			continue;
		}
		if (SdfInstancesRegistered >= Maho::KVoxelSdfMaxInstances
			|| SdfInstancesRegistered >= KMaxSdfOccluders)
		{
			if (!bSdfInstancesLogged)
			{
				bSdfInstancesLogged = true;
				MAHO_LOG_WARN("SceneRenderer",
					"the VoxelSDF instance budget ({} occluders of a {} instance table) is exhausted: the "
					"remaining GI objects compose no occluder into the distance field",
					KMaxSdfOccluders, Maho::KVoxelSdfMaxInstances);
			}
			break;
		}
		// The object's LOCAL AABB, exactly the one its cards were projected from, so the field and the
		// cards describe the same box.
		const Maho::FVec3 LocalCenter{ (Object.LocalBoundsMin.X + Object.LocalBoundsMax.X) * 0.5f,
			(Object.LocalBoundsMin.Y + Object.LocalBoundsMax.Y) * 0.5f,
			(Object.LocalBoundsMin.Z + Object.LocalBoundsMax.Z) * 0.5f };
		const Maho::FVec3 LocalSize{ Object.LocalBoundsMax.X - Object.LocalBoundsMin.X,
			Object.LocalBoundsMax.Y - Object.LocalBoundsMin.Y,
			Object.LocalBoundsMax.Z - Object.LocalBoundsMin.Z };
		if (!(LocalSize.X > 0.0f) || !(LocalSize.Y > 0.0f) || !(LocalSize.Z > 0.0f))
		{
			continue;
		}
		Maho::FSdfInstanceDesc Desc{};
		// The baked block IS the unit cube, so its local bounds are the unit cube's.
		Desc.LocalBoundsMin = Maho::FVec3{ -0.5f, -0.5f, -0.5f };
		Desc.LocalBoundsMax = Maho::FVec3{ 0.5f, 0.5f, 0.5f };
		// `objectMatrix * translate(centre) * scale(size)`: the unit cube becomes THIS object's box,
		// including its rotation and any non-uniform scale the instance was authored with.
		Desc.LocalToWorld   = Object.LastMatrix * Maho::FMat4::Translation(LocalCenter)
			* Maho::FMat4::Scale(LocalSize);
		Desc.SdfAssetId     = SdfUnitCubeAssetId;
		Desc.bTwoSided      = false;
		Desc.MaxDrawDistance = 0.0f;
		Desc.DebugName      = "SceneRenderer.SurfaceCacheGi.Occluder";
		if (!VoxelSdf->RegisterSdfInstance(Desc))
		{
			// A degenerate desc (a zero-extent box) is skipped, not retried: it would compose nothing.
			Object.bSdfInstanceRegistered = true;
			continue;
		}
		Object.bSdfInstanceRegistered = true;
		++SdfInstancesRegistered;
	}
	if (SdfInstancesRegistered > 0u && SdfInstancesRegistered != SdfInstancesReported)
	{
		// Reported on every CHANGE, not once: the registration is budgeted at
		// `KMaxGiObjectRegistrationsPerFrame` new objects per frame, so a one-shot line always captured the
		// first frame's eight and reported "8 occluders" for a level that finishes with the full
		// `KMaxSdfOccluders`. The last line of a run is the honest count.
		SdfInstancesReported = SdfInstancesRegistered;
		MAHO_LOG_INFO("SceneRenderer",
			"VoxelSDF occlusion armed: {} of {} GI object(s) composed into cascade 0 of the global distance "
			"field ({}^3 ring centred on the camera)",
			SdfInstancesRegistered, KMaxSdfOccluders, VoxelSdf->GetConfig().ClipmapResolution);
	}
}

void FSceneRendererModule::ReleaseOwnedVoxelSdf()
{
	// The mirror image of `EnsureVoxelSdfInitialized`, and the `0`-leak half of Gap #2 / 2.1: the clipmap
	// is four 3D textures plus two compute pipelines, and `IRenderFeature::ReleaseResources` (which is
	// where this is called) is the LAST window in which they can be destroyed while the device is alive.
	if (!bOwnedVoxelSdfInit)
	{
		return;
	}
	// ALWAYS re-probe, never the cached pointer: `VoxelSDF.dll` is installed AFTER this plugin, so the
	// module manager uninstalls it BEFORE us and a cached pointer would already be dangling by the time
	// this runs. A probe answers `nullptr` once its service slot is withdrawn -- which is also the state
	// in which its own `IModule::Shutdown` already destroyed the clipmap, so the leak is still zero.
	VoxelSdf = Maho::GetVoxelSDF();
	if (VoxelSdf != nullptr)
	{
		VoxelSdf->Shutdown();
	}
	bOwnedVoxelSdfInit  = false;
	bVoxelSdfLogged     = false;
	bSdfInstancesLogged = false;
	SdfInstancesReported = 0u;
	SdfUnitCubeAssetId  = Maho::KSdfInvalidAssetId;
	SdfInstancesRegistered = 0u;
	bVoxelSdfCameraValid   = false;
	VoxelSdfLastCamera     = Maho::FVec3{ 0.0f, 0.0f, 0.0f };
	MAHO_LOG_INFO("SceneRenderer",
		"VoxelSDF global distance field shut down (clipmap, staging and compose pipelines released)");
}

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// Gap #4 / 4.3: the THIN normal + roughness G-buffer producer
// ══════════════════════════════════════════════════════════════════════════════════════════════════

bool FSceneRendererModule::EnsureThinNormalPipeline()
{
	if (ThinNormalPipeline.IsValid())
	{
		return true;
	}
	if (Render == nullptr || RHI == nullptr || !bResourcesReady)
	{
		return false;
	}
	if (ThinNormalVertexSpirv.empty())
	{
		// ONE `Preamble` part: the whole `.glsl` (one oversized triangle, no block at all).
		const std::string ThinNormalVertexSource =
			Maho::SceneRendererShaders::BuildSceneRendererThinNormalVertexSource();
		std::string Diagnostic;
		Maho::IShaderProgramLibrary* const ShaderLib = Maho::GetShaderProgramLibrary();
		if (ShaderLib == nullptr
			|| !ShaderLib->AcquireGlslStage(ThinNormalVertexSource, Maho::EShaderStageType::Vertex,
				"SceneRenderer.ThinNormal.Vertex", ThinNormalVertexSpirv, &Diagnostic))
		{
			MAHO_LOG_ERROR("SceneRenderer", "the thin normal / roughness vertex stage failed to compile: {}",
				Diagnostic.empty() ? std::string("the ShaderProgram service is not installed") : Diagnostic);
			return false;
		}
	}
	if (ThinNormalFragmentSpirv.empty())
	{
		// The camera block lands at its ONE marker: the five rows and their offsets come from
		// `Shaders/Blocks/ThinNormal.block` (one `BlockDeclaration` part, one `AssembleShaderProgram`).
		const std::string ThinNormalSource =
			Maho::SceneRendererShaders::BuildSceneRendererThinNormalFragmentSource();
		std::string Diagnostic;
		Maho::IShaderProgramLibrary* const ShaderLib = Maho::GetShaderProgramLibrary();
		if (ShaderLib == nullptr
			|| !ShaderLib->AcquireGlslStage(ThinNormalSource, Maho::EShaderStageType::Fragment,
				"SceneRenderer.ThinNormal.Fragment", ThinNormalFragmentSpirv, &Diagnostic))
		{
			MAHO_LOG_ERROR("SceneRenderer",
				"the thin normal / roughness fragment stage failed to compile: {}",
				Diagnostic.empty() ? std::string("the ShaderProgram service is not installed") : Diagnostic);
			return false;
		}
	}

	Maho::FRHIGraphicsPipelineDesc Desc{};
	Desc.VertexSpirv      = ThinNormalVertexSpirv;
	Desc.FragmentSpirv    = ThinNormalFragmentSpirv;
	// No vertex bindings and no attributes: the vertex stage draws ONE oversized triangle from
	// `gl_VertexIndex`, which is what `Draw(3)` with no bound stream means.
	Desc.ColorFormat      = Maho::KNormalRoughnessFormat;
	Desc.DepthFormat      = Maho::ERHIFormat::Unknown;
	Desc.PushConstantBytes          = 0u;
	// Derived from ThinNormal.block's generated binding: the thin pass declares ONE uniform buffer, and
	// the same number is what BindUniformBuffer below receives.
	Desc.UniformBindingCount        = static_cast<std::uint32_t>(Maho::SceneRendererDetail::KThinNormalBinding) + 1u;
	Desc.SampledTextureBindingCount = 1u; // binding 4 = the primary view's depth
	Desc.StorageBufferBindingCount  = 0u;
	Desc.StorageImageBindingCount   = 0u;
	Desc.bDepthTest  = false;
	Desc.bDepthWrite = false;
	Desc.CullMode    = Maho::ERHICullMode::None;
	Desc.DebugName   = "SceneRenderer.ThinNormalRoughness";
	ThinNormalPipeline = Render->GetOrCreateGraphicsPipeline(Desc);
	if (!ThinNormalPipeline.IsValid())
	{
		MAHO_LOG_ERROR("SceneRenderer", "the thin normal / roughness pipeline could not be created");
		return false;
	}
	return true;
}

void FSceneRendererModule::RecordThinNormalRoughness(Maho::IRDGBuilder& RDG,
	const Maho::FRHIExtent2D& Extent, const Maho::FRenderSceneSnapshot& Snapshot)
{
	// Withdraw FIRST: the handle is republished below only when this frame really produced the image, so a
	// frame whose producer bailed out can never hand the tracer a stale one.
	GiNormalRoughnessTarget = {};
	if (RHI == nullptr || Render == nullptr || Extent.Width == 0u || Extent.Height == 0u)
	{
		return;
	}
	const Maho::IRenderKitService* const Kit = Maho::GetRenderKit();
	if (Kit == nullptr || !Kit->IsHdrPipelineEnabled())
	{
		return;
	}
	const Maho::FRHITextureHandle Target = Kit->GetNormalRoughnessTexture(0);
	if (!Target.IsValid())
	{
		// The kit creates it in its own `Setup` pass, which runs BEFORE this stage: an invalid handle here
		// means the target really is absent this frame (HDR was switched off mid-frame, or the extent was
		// zero), and the tracer must be skipped rather than bound to nothing.
		if (!bThinNormalLogged)
		{
			bThinNormalLogged = true;
			MAHO_LOG_WARN("SceneRenderer",
				"the thin normal / roughness target is not live this frame: hybrid reflections stay off");
		}
		return;
	}
	if (!EnsureThinNormalPipeline() || Extent.Width != Kit->GetRenderExtent().Width
		|| Extent.Height != Kit->GetRenderExtent().Height)
	{
		return;
	}
	// A ring slot whose uniform buffer is gone (a release raced the frame) is not a reason to bind garbage.
	if (SlotCount == 0u)
	{
		return;
	}

	const Maho::FRDGTextureHandle DepthGraph = RDG.ImportRenderTarget(Maho::KRTScene3DDepth);
	const Maho::FRDGTextureHandle TargetGraph = RDG.ImportRenderTarget(Maho::KRTScene3DNormalRoughness);
	if (!DepthGraph.IsValid() || !TargetGraph.IsValid())
	{
		return;
	}

	const Maho::FRenderCamera& Camera = Snapshot.Camera;
	const float Aspect = static_cast<float>(Extent.Width) / static_cast<float>(Extent.Height);
	FThinNormalUniforms Uniforms{};
	Uniforms.CameraPosition = Maho::FVec4{ Camera.Position,
		std::tan((std::max)(Camera.FovYRadians, 1.0e-3f) * 0.5f) };
	// The camera's basis is read out of its VIEW matrix (the same source the probe gather uses), so the
	// world position this pass reconstructs and the one the tracer reconstructs cannot disagree.
	Uniforms.CameraForward = Maho::FVec4{ Maho::FVec3{ -Camera.ViewMatrix.At(0, 2),
		-Camera.ViewMatrix.At(1, 2), -Camera.ViewMatrix.At(2, 2) }, Aspect };
	Uniforms.CameraRight = Maho::FVec4{ Maho::FVec3{ Camera.ViewMatrix.At(0, 0),
		Camera.ViewMatrix.At(1, 0), Camera.ViewMatrix.At(2, 0) }, Camera.NearZ };
	Uniforms.CameraUp = Maho::FVec4{ Maho::FVec3{ Camera.ViewMatrix.At(0, 1), Camera.ViewMatrix.At(1, 1),
		Camera.ViewMatrix.At(2, 1) }, Camera.FarZ };
	Uniforms.Viewport = Maho::FVec4{ static_cast<float>(Extent.Width), static_cast<float>(Extent.Height),
		KThinNormalRoughness, KThinNormalSkyRoughness };

	const Maho::FTaskHandle ThinTask = RDG.AddPass("SceneRenderer.ThinNormalRoughness",
		[this, DepthGraph, TargetGraph, Uniforms, Extent](Maho::IRDGPassBuilder& Pass) -> Maho::FRDGExecuteFn
		{
			// The depth is the DRAW's output and the target is this pass's output: declaring both is what
			// orders this pass after the opaque draw, and the `ColorAttachment -> ShaderRead` transition
			// the reflection tracer needs is the RDG's own doing (it is claimed by that pass as a read).
			Pass.ReadTexture(DepthGraph, Maho::ERHITextureState::ShaderRead);
			Pass.WriteTexture(TargetGraph, Maho::ERHITextureState::ColorAttachment);
			return [this, DepthGraph, TargetGraph, Uniforms, Extent](
				const Maho::FRDGPassContext& Context)
			{
				Maho::IRHI* const Rhi = Maho::GetRHI();
				if (Rhi == nullptr || !ThinNormalPipeline.IsValid())
				{
					return;
				}
				const Maho::FRHIBufferHandle UniformBuffer =
					ThinNormalUniformBuffers[Context.Slot % KMaxFeatureSlots];
				if (!UniformBuffer.IsValid())
				{
					return;
				}
				(void)Rhi->UploadBuffer(UniformBuffer,
					std::as_bytes(std::span<const FThinNormalUniforms>(&Uniforms, 1u)));

				Maho::IRHICommandList& List = Context.CommandList;
				Maho::FRHIRenderingColorAttachment Color{};
				Color.Texture    = Context.GetRHITexture(TargetGraph);
				Color.LoadOp     = Maho::ERHILoadOp::Clear;
				Color.StoreOp    = Maho::ERHIStoreOp::Store;
				Color.ClearValue = Maho::FRHIClearColor{ 0.0f, 1.0f, 0.0f, KThinNormalSkyRoughness };
				if (!Color.Texture.IsValid())
				{
					return;
				}
				Maho::FRHIRenderingInfo Info{};
				Info.RenderArea       = Extent;
				Info.ColorAttachments = std::span<const Maho::FRHIRenderingColorAttachment>(&Color, 1);
				Info.DepthAttachment  = nullptr;
				List.BeginRendering(Info);
				List.SetViewport(0.0f, 0.0f, static_cast<float>(Extent.Width),
					static_cast<float>(Extent.Height));
				List.SetScissor(0, 0, Extent.Width, Extent.Height);
				List.BindPipeline(ThinNormalPipeline);
				List.BindUniformBuffer(Maho::SceneRendererDetail::KThinNormalBinding, UniformBuffer);
				List.BindSampledTexture(0u, Context.GetRHITexture(DepthGraph),
					Maho::ERHISamplerType::NearestClamp);
				List.Draw(3u, 1u, 0u, 0u);
				List.EndRendering();
			};
		});
	if (ThinTask.IsValid())
	{
		// Published ONLY now: what the tracer receives is the handle of the image this frame's pass wrote.
		GiNormalRoughnessTarget = Target;
	}
}

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// Gap #2 / 2.2: the Lumen Screen Probe Gather + the roughness-adaptive hybrid reflections
// ══════════════════════════════════════════════════════════════════════════════════════════════════

void FSceneRendererModule::DriveSurfaceCacheIndirect(Maho::IRDGBuilder& RDG, const Maho::FRHIExtent2D& Extent)
{
	// The two radiance sources the forward pass samples instead of the analytic gradient, and the reason
	// this is LATE-BOUND: a process without `SurfaceCache.dll`, or one whose device refused the images,
	// must keep the exact pre-Gap-#2 shading. `bGiIndirectArmed` is what the publish above republishes.
	bGiIndirectArmed = false;
	if (SurfaceCache == nullptr || !SurfaceCache->IsInitialized() || !bSurfaceCacheGiSwitch)
	{
		return;
	}
	Maho::IRenderKitService* const Kit = Maho::GetRenderKit();
	if (RHI == nullptr || Kit == nullptr || Extent.Width == 0u || Extent.Height == 0u)
	{
		return;
	}

	// ── (a) CREATE / REBUILD at the viewport's extent ────────────────────────────────────────────────
	//
	// Both mechanisms are sized from the viewport (the probe grid is `ceil(W / 16) x ceil(H / 16)` and the
	// reflection colour is `W x H`), so a RESIZE has to recreate them. The service destroys the previous
	// images itself inside the two `Initialize*` calls -- that is the "safe rebuild on a viewport change,
	// zero leaked handles" contract, and the reason this feature stores no texture handle of its own.
	if (Extent.Width != GiIndirectExtent.Width || Extent.Height != GiIndirectExtent.Height)
	{
		Maho::FScreenProbeGatherConfig ProbeConfig{};
		ProbeConfig.DownsampleFactor     = Maho::KScreenProbeDownsampleFactor;
		ProbeConfig.OctahedronResolution = Maho::KScreenProbeOctahedronResolution;
		SurfaceCache->SetScreenProbeGatherConfig(ProbeConfig);
		const bool bProbes      = SurfaceCache->InitializeScreenProbes(Extent.Width, Extent.Height);
		const bool bReflections = SurfaceCache->InitializeHybridReflections(Extent.Width, Extent.Height);
		if (!bProbes || !bReflections)
		{
			if (!bGiIndirectWarned)
			{
				bGiIndirectWarned = true;
				MAHO_LOG_WARN("SceneRenderer",
					"SurfaceCache refused the indirect radiance sources (probes={} reflections={}): the "
					"forward pass keeps the analytic sky / ground gradient",
					bProbes ? 1 : 0, bReflections ? 1 : 0);
			}
			return;
		}
		GiScreenProbeOctahedron = ProbeConfig.OctahedronResolution;
		GiScreenProbeStride     = ProbeConfig.DownsampleFactor;
		GiIndirectExtent        = Extent;
	}

	// ── (b) THE FRAME'S INPUTS ──────────────────────────────────────────────────────────────────────
	//
	// The two images come from the FRAME GRAPH, not from a raw handle: `ImportRenderTarget` is what
	// makes this pass a first-class consumer of the targets the opaque draw and the sky wrote, so the
	// RDG records the `ColorAttachment -> ShaderRead` / `DepthAttachment -> ShaderRead` transitions and
	// the read-after-write edges for us. Sampling a raw handle instead would read whatever layout the
	// previous frame left behind -- the exact validation error this comment exists to prevent.
	const Maho::FRDGTextureHandle DepthGraph = RDG.ImportRenderTarget(Maho::KRTScene3DDepth);
	const Maho::FRDGTextureHandle ColorGraph = RDG.ImportRenderTarget(Maho::KRTScene3DColorHdr);
	// Gap #4 / 4.3: the thin G-buffer this frame's producer wrote. Importing it into the graph is what
	// orders this pass after `SceneRenderer.ThinNormalRoughness` and turns its
	// `ColorAttachment -> ShaderRead` transition into a claim instead of a hand-written barrier -- the exact
	// validation error that binding a raw handle across a pass boundary used to produce.
	const Maho::FRDGTextureHandle NormalGraph = GiNormalRoughnessTarget.IsValid()
		? RDG.ImportRenderTarget(Maho::KRTScene3DNormalRoughness) : Maho::FRDGTextureHandle{};
	Maho::ISceneMirror* const Mirror = Maho::GetSceneMirror();
	if (!DepthGraph.IsValid() || !ColorGraph.IsValid() || Mirror == nullptr)
	{
		return;
	}
	const std::shared_ptr<const Maho::FRenderSceneSnapshot> Snapshot = Mirror->AcquireLatestSnapshot();
	if (!Snapshot)
	{
		return;
	}
	const Maho::FRenderSceneEnvironment& Environment = Mirror->GetEnvironment();

	// The camera / sun the probes trace with, taken from the SAME snapshot the draw used: the probe that
	// covers a pixel and the pixel itself must share one view, or a probe's reprojection lands elsewhere.
	const float Aspect = static_cast<float>(Extent.Width) / static_cast<float>(Extent.Height);
	const Maho::FMat4 Projection = Maho::FMat4::Perspective(Snapshot->Camera.FovYRadians, Aspect,
		Snapshot->Camera.NearZ, Snapshot->Camera.FarZ);
	const Maho::FMat4 ViewProj = Projection * Snapshot->Camera.ViewMatrix;
	const Maho::FVec3 ToSun = (Environment.SunDirection.LengthSq() > Maho::KMathEpsilonSq)
		? Environment.SunDirection.Normalized() : Maho::FVec3{ 0.0f, 1.0f, 0.0f };
	const bool bResetHistory = !bGiIndirectHistoryValid
		|| Extent.Width != GiIndirectExtent.Width || Extent.Height != GiIndirectExtent.Height;

	Maho::FScreenProbeGatherDesc ProbeDesc{};
	ProbeDesc.ViewportWidth       = Extent.Width;
	ProbeDesc.ViewportHeight      = Extent.Height;
	ProbeDesc.ViewProj            = ViewProj;
	ProbeDesc.PrevViewProj        = bGiIndirectHistoryValid ? GiIndirectPrevViewProj : ViewProj;
	ProbeDesc.CameraWorldPosition = Snapshot->Camera.Position;
	ProbeDesc.CameraRight         = Maho::FVec3{ Snapshot->Camera.ViewMatrix.At(0, 0),
		Snapshot->Camera.ViewMatrix.At(1, 0), Snapshot->Camera.ViewMatrix.At(2, 0) };
	ProbeDesc.CameraUp            = Maho::FVec3{ Snapshot->Camera.ViewMatrix.At(0, 1),
		Snapshot->Camera.ViewMatrix.At(1, 1), Snapshot->Camera.ViewMatrix.At(2, 1) };
	ProbeDesc.CameraForward       = Maho::FVec3{ -Snapshot->Camera.ViewMatrix.At(0, 2),
		-Snapshot->Camera.ViewMatrix.At(1, 2), -Snapshot->Camera.ViewMatrix.At(2, 2) };
	ProbeDesc.TanHalfFovY         = std::tan((std::max)(Snapshot->Camera.FovYRadians, 1.0e-3f) * 0.5f);
	ProbeDesc.Aspect              = Aspect;
	ProbeDesc.NearPlane           = Snapshot->Camera.NearZ;
	ProbeDesc.FarPlane            = Snapshot->Camera.FarZ;
	ProbeDesc.SunDirection        = ToSun;
	ProbeDesc.SunColorHdr         = Environment.SunColor * (std::max)(Environment.SunIntensity, 0.0f);
	ProbeDesc.SkySh               = GiSkySh;
	ProbeDesc.bResetHistory       = bResetHistory;
	ProbeDesc.FrameIndex          = GiIndirectFrameIndex;
	// The two handles are filled INSIDE the pass body from the graph (`Context.GetRHITexture`): a
	// handle resolved here would be pinned to whatever ring slot was current at SETUP time.
	ProbeDesc.DepthTexture        = {};
	ProbeDesc.SceneColorTexture   = {};

	Maho::FHybridReflectionDesc ReflectionDesc{};
	ReflectionDesc.ScreenExtent        = Extent;
	ReflectionDesc.ViewProj            = ProbeDesc.ViewProj;
	ReflectionDesc.PrevViewProj        = ProbeDesc.PrevViewProj;
	ReflectionDesc.CameraWorldPosition = ProbeDesc.CameraWorldPosition;
	ReflectionDesc.CameraForward       = ProbeDesc.CameraForward;
	ReflectionDesc.CameraRight         = ProbeDesc.CameraRight;
	ReflectionDesc.CameraUp            = ProbeDesc.CameraUp;
	ReflectionDesc.TanHalfFovY         = ProbeDesc.TanHalfFovY;
	ReflectionDesc.Aspect              = Aspect;
	ReflectionDesc.NearPlane           = ProbeDesc.NearPlane;
	ReflectionDesc.FarPlane            = ProbeDesc.FarPlane;
	ReflectionDesc.SunDirection        = ToSun;
	ReflectionDesc.SunColorHdr         = ProbeDesc.SunColorHdr;
	ReflectionDesc.SkySh               = GiSkySh;
	ReflectionDesc.bResetHistory       = bResetHistory;
	ReflectionDesc.FrameIndex          = GiIndirectFrameIndex;
	ReflectionDesc.DepthTexture            = {};
	ReflectionDesc.SceneColorTexture       = {};
	// RESOLVED INSIDE THE PASS BODY, never from a raw slot handle. A named render target is RING-BUFFERED
	// (`IRenderService::GetRenderTargetTexture(Name, Slot)`), so `Kit->GetNormalRoughnessTexture(0)` names
	// SLOT 0's image while this frame draws into the CURRENT slot: handing that handle to the tracer binds
	// an image nothing transitioned this frame, which the validation layer reports as
	// `VUID-vkCmdDraw-None-09600 ... expected SHADER_READ_ONLY_OPTIMAL, current layout UNDEFINED`. The
	// handle below is therefore filled from `Context.GetRHITexture(NormalGraph)` -- the same rule the depth
	// and scene-colour handles already follow.
	ReflectionDesc.NormalRoughnessTexture  = {};
	ReflectionDesc.ScreenProbeRadianceTexture = SurfaceCache->GetScreenProbeRadianceTexture();
	// The reflection tracer reads a WORLD-NORMAL + ROUGHNESS G-buffer. It is the `ThinNormalRoughness`
	// target this feature publishes to `GPUDriven` (see `PublishViews`) AND writes itself every frame (see
	// `RecordThinNormalRoughness`), and a frame without it would bind an invalid descriptor -- so reflections
	// are SKIPPED rather than faked, and the probe atlas alone carries the specular IBL. That is the plan's
	// documented "if the normal/roughness source is available" branch, not a silent fallback.
	//
	// The PREDICATE is this feature's own publication (`GiNormalRoughnessTarget`, set only by a producer that
	// really recorded its pass this frame), not the kit's accessor: a target that exists but was not written
	// this frame would trace against last frame's normals.
	const bool bReflections = GiNormalRoughnessTarget.IsValid() && NormalGraph.IsValid();

	// ── (c) RECORD: the gather, then the reflections that consume it ─────────────────────────────────
	//
	// ONE RDG pass and ONE recorded body: the reflection trace READS the atlas the gather just wrote, and
	// the service owns both images' layouts (it transitions them itself), so a single command list is what
	// makes that order a fact instead of a hope.
	Maho::ISurfaceCacheService* const Cache = SurfaceCache;
	Maho::FVec3 CameraPosition = ProbeDesc.CameraWorldPosition;
	(void)RDG.AddPass("SceneRenderer.ScreenProbeGather",
		[Cache, ProbeDesc, ReflectionDesc, bReflections, bResetHistory, DepthGraph, ColorGraph, NormalGraph,
			this](Maho::IRDGPassBuilder& Pass) -> Maho::FRDGExecuteFn
		{
			// The two SCENE images are graph resources: declaring the reads is what orders this pass
			// after the draw / the sky and transitions them to `ShaderRead`. The SPI / reflection
			// images are the service's, and it records its own barriers for them.
			Pass.ReadTexture(DepthGraph, Maho::ERHITextureState::ShaderRead);
			Pass.ReadTexture(ColorGraph, Maho::ERHITextureState::ShaderRead);
			// The thin G-buffer is a graph resource TOO: this claim is what orders the trace after the
			// producer above and hands it the `ShaderRead` layout the tracer samples.
			if (NormalGraph.IsValid() && bReflections)
			{
				Pass.ReadTexture(NormalGraph, Maho::ERHITextureState::ShaderRead);
			}
			return [Cache, ProbeDesc, ReflectionDesc, bReflections, bResetHistory, DepthGraph, ColorGraph,
					   NormalGraph, this](const Maho::FRDGPassContext& Context)
			{
				Maho::IRHI* const Rhi = Maho::GetRHI();
				if (Cache == nullptr || Rhi == nullptr)
				{
					return;
				}
				// Resolve THIS frame's ring slot for the two scene images, then hand the service a
				// fully-populated desc (it never holds a caller pointer past the call).
				Maho::FScreenProbeGatherDesc Probe = ProbeDesc;
				Probe.DepthTexture      = Context.GetRHITexture(DepthGraph);
				Probe.SceneColorTexture = Context.GetRHITexture(ColorGraph);
				Maho::FHybridReflectionDesc Reflection = ReflectionDesc;
				Reflection.DepthTexture       = Probe.DepthTexture;
				Reflection.SceneColorTexture  = Probe.SceneColorTexture;
				// THIS frame's slot of the thin G-buffer (see the note at the desc above: a raw
				// `GetRenderTargetTexture(Name, 0)` handle would name the wrong ring slot).
				Reflection.NormalRoughnessTexture = NormalGraph.IsValid()
					? Context.GetRHITexture(NormalGraph) : Maho::FRHITextureHandle{};
				if (!Probe.DepthTexture.IsValid() || !Probe.SceneColorTexture.IsValid())
				{
					return;
				}
				const bool bTraceable = bReflections && Reflection.NormalRoughnessTexture.IsValid();
				const bool bGather = Cache->RecordScreenProbeGather(*Rhi, Context.CommandList, Probe);
				bool bTrace = false;
				if (bTraceable)
				{
					bTrace = Cache->RecordHybridReflections(*Rhi, Context.CommandList, Reflection);
				}
				bGiIndirectArmed = bGather && Cache->GetScreenProbeRadianceTexture().IsValid()
					&& (!bTraceable || (bTrace && Cache->GetReflectionColorTexture().IsValid()));
			};
		});

	// The history latch: the NEXT frame reprojects against THIS frame's matrices, which is the only thing
	// a temporal reprojection may mean.
	GiIndirectPrevViewProj   = ViewProj;
	bGiIndirectHistoryValid  = true;
	++GiIndirectFrameIndex;
	(void)CameraPosition;

	if (!bGiIndirectLogged)
	{
		bGiIndirectLogged = true;
		// `[[maybe_unused]]`: `MAHO_LOG_INFO` compiles out in a Shipping build, and the two counts exist
		// only for the diagnostic line below (a warning-free Shipping build is a hard requirement here).
		[[maybe_unused]] const std::uint32_t ProbesX =
			(Extent.Width + GiScreenProbeStride - 1u) / GiScreenProbeStride;
		[[maybe_unused]] const std::uint32_t ProbesY =
			(Extent.Height + GiScreenProbeStride - 1u) / GiScreenProbeStride;
		// Gap #4 / 4.3: the `HybridReflections ON` half of this line is now an OBSERVATION, not a
		// configuration echo. `bReflections` is true only when this frame's producer really published a
		// `R16G16B16A16_SFloat` world-normal + roughness image (see `RecordThinNormalRoughness`), so a run
		// that prints `ON` has traced against a real G-buffer and a run that prints `off` really had none.
		MAHO_LOG_WARN("SceneRenderer",
			"Lumen SPG + HybridReflections {} (probes={}x{} of {}x{} octahedral radiance, reflections {}x{} "
			"{} ({}), tracer screen-probe-radiance + SSR + L2 sky SH)",
			bReflections ? "ON" : "OFF", ProbesX, ProbesY, GiScreenProbeOctahedron, GiScreenProbeOctahedron,
			Extent.Width, Extent.Height,
			bReflections ? "ON" : "off (no normal/roughness G-buffer)",
			bReflections ? "R16G16B16A16_SFloat world-normal + roughness" : "absent");
	}
}

void FSceneRendererModule::PublishSurfaceCacheGi()
{
	if (Driven == nullptr)
	{
		return;
	}
	Maho::FGPUDrivenSurfaceCacheGiDesc Desc;
	if (SurfaceCache == nullptr || !SurfaceCache->IsInitialized() || !bSurfaceCacheGiSwitch)
	{
		// WITHDRAWN: an unusable descriptor is what makes the next draw pass select the plain variant.
		Driven->SetSurfaceCacheGi(Desc);
		Driven->SetSurfaceCacheGiEnabled(false);
		return;
	}

	// The two record mirrors come from the CACHE, never from a private copy: the plugin owns the SSBO and
	// the CPU mirror, and its own upload path keeps them equal.
	const std::vector<Maho::FSurfaceCacheCardGpu>&      Cards  = SurfaceCache->GetCardRecords();
	const std::vector<Maho::FSurfaceCacheMeshCardsGpu>& Meshes = SurfaceCache->GetMeshCardsRecords();
	std::uint32_t LiveCards   = 0u;
	std::uint32_t LiveObjects = 0u;
	for (const Maho::FSurfaceCacheCardGpu& Card : Cards)
	{
		LiveCards += ((Card.Meta[3] & 1u) != 0u) ? 1u : 0u;
	}
	for (const Maho::FSurfaceCacheMeshCardsGpu& Mesh : Meshes)
	{
		LiveObjects += ((Mesh.Meta[3] & 1u) != 0u) ? 1u : 0u;
	}

	Desc.SkySh             = Maho::FGPUDrivenSkySh9{};
	static_assert(sizeof(Maho::FGPUDrivenSkySh9) == sizeof(Maho::FSkySh9),
		"the SH record crosses the DLL boundary as bytes: the two layouts must agree");
	std::memcpy(&Desc.SkySh, &GiSkySh, sizeof(Desc.SkySh));
	Desc.CardBuffer        = SurfaceCache->GetCardBuffer();
	Desc.MeshCardsBuffer   = SurfaceCache->GetMeshCardsBuffer();
	Desc.RadianceAtlas     = SurfaceCache->GetRadianceAtlas();
	Desc.DepthAtlas        = SurfaceCache->GetDepthAtlas();
	Desc.AtlasSize         = static_cast<float>(SurfaceCache->GetConfig().AtlasSize);
	Desc.DepthTolerance    = SurfaceCache->GetConfig().DepthTolerance;
	// ── ENERGY CONSERVATION, not "card radiance is the final colour" ────────────────────────────────
	//
	// `GDIndirectAmbient` (and its CPU twin) adds `Cards * CardRadianceScale + Sky * SkyShScale` and then
	// multiplies that by `BaseLinear`. The card radiance is a RADIANCE (it already carries the albedo, the
	// sun and the sky of the card's own surface), so adding it at `1.0` means "the indirect light at this
	// pixel equals a whole extra direct-lit surface" -- measured as the local `+0.82` blow-out on imported
	// geometry. `0.35` is the fraction a real 1-bounce transport returns to a receiving diffuse surface
	// (`~0.7 albedo / pi`), i.e. a soft, visible colour bleed that can never read as a second sun.
	//
	// W3-R3-R1: `0.35` -> `0.55`. A card carries the radiance of ONE bounce, and a real interior hall is
	// never a single-bounce transport: the light that reaches a mid-corridor floor has already reflected off
	// the ceiling, the trusses and the far wall (UE's `SurfaceCache` re-gathers its multi-bounce irradiance
	// for exactly that reason). The extra `0.20` is the second-bounce share this gather cannot see, and it
	// is what lifts the aisle from `meanLuma 0.181` towards the reference `0.289` instead of inflating the
	// already-lit foreground: the cards only cover the objects the atlas really baked.
	Desc.CardRadianceScale = 0.55f;
	// `GDSurfaceCacheSkyIrradiance(N)` already returns `L` (not `pi L`) for a uniform dome, so the L2 SH
	// term is the same radiometric quantity the non-GI hemisphere term is. `0.75` keeps a slight artistic
	// bias of the indirect sky below the directly-shaded ambient so opening GI never lifts the frame's
	// overall level (the old `0.35` under-lit, and `1.0` double-counted the sky the cards already carry).
	Desc.SkyShScale        = 0.75f;
	Desc.SkyShCosThetaAO   = 0.0f;
	Desc.CardCount         = LiveCards;
	Desc.ObjectCount       = LiveObjects;
	// The channel is only meaningful once the relight has produced radiance: before that the radiance
	// atlas is still zeroed and the term would read as "no light" while claiming to be the real channel.
	Desc.bEnabled = bSurfaceCacheGiSwitch && SurfaceCache->GetStats().RelightPasses > 0u;

	// ── Gap #2 / 2.2: the SPG atlas + the hybrid-reflection colour ─────────────────────────────────
	//
	// Published on the SAME descriptor because the shader consumes them in the same arm. The handles are
	// the service's (`GetScreenProbeRadianceTexture` / `GetReflectionColorTexture`) and stay valid until
	// its next `Initialize*` or its `ReleaseResources`, so publishing them here costs nothing and cannot
	// outlive the images. `bGiIndirectArmed` is set by the RECORD path of the PREVIOUS frame (see
	// `DriveSurfaceCacheIndirect`), which is exactly the one-frame latency the shader documents.
	Desc.ScreenProbeRadiance              = SurfaceCache->GetScreenProbeRadianceTexture();
	Desc.ReflectionColor                  = SurfaceCache->GetReflectionColorTexture();
	Desc.ScreenProbeOctahedronResolution  = GiScreenProbeOctahedron;
	Desc.ScreenProbeDownsampleFactor      = GiScreenProbeStride;
	Desc.bScreenProbeLighting             = bGiIndirectArmed;

	Driven->SetSurfaceCacheGi(Desc);
	Driven->SetSurfaceCacheGiEnabled(bSurfaceCacheGiSwitch);
	if (Desc.IsUsable() != bGiLastPublishedUsable)
	{
		bGiLastPublishedUsable = Desc.IsUsable();
		MAHO_LOG_INFO("SceneRenderer", "SurfaceCache GI channel {} ({} cards / {} objects, relight passes {})",
			Desc.IsUsable() ? "ARMED" : "withdrawn", Desc.CardCount, Desc.ObjectCount,
			SurfaceCache->GetStats().RelightPasses);
	}

	if (!bSurfaceCacheGiLogged && Desc.IsUsable())
	{
		bSurfaceCacheGiLogged = true;
		MAHO_LOG_INFO("SceneRenderer",
			"3A SurfaceCache GI armed: {} live cards / {} objects, atlas {} texels, SH energy {:.3f}",
			Desc.CardCount, Desc.ObjectCount, SurfaceCache->GetConfig().AtlasSize,
			static_cast<double>(GiSkySh.Coefficient[0][0] + GiSkySh.Coefficient[0][1]
				+ GiSkySh.Coefficient[0][2]));
	}
	else if (!Desc.IsUsable() && !bSurfaceCacheGiWarned)
	{
		bSurfaceCacheGiWarned = true;
		MAHO_LOG_INFO("SceneRenderer",
			"SurfaceCache GI is published but not usable yet ({} cards / {} objects, relight passes {}, "
			"enabled={} cards={} meshCards={} radiance={} depth={} atlas={} tol={} shSane={})",
			Desc.CardCount, Desc.ObjectCount, SurfaceCache->GetStats().RelightPasses,
			Desc.bEnabled ? 1 : 0, Desc.CardBuffer.IsValid() ? 1 : 0,
			Desc.MeshCardsBuffer.IsValid() ? 1 : 0, Desc.RadianceAtlas.IsValid() ? 1 : 0,
			Desc.DepthAtlas.IsValid() ? 1 : 0, static_cast<double>(Desc.AtlasSize),
			static_cast<double>(Desc.DepthTolerance), Desc.SkySh.IsSane() ? 1 : 0);
	}
}

void FSceneRendererModule::DriveSurfaceCacheGi(Maho::IRDGBuilder& RDG)
{
	(void)RDG;
	// The A/B switch: `MAHO_SURFACE_CACHE_GI=0` forces the pre-W0.2 hemisphere ambient on the SAME scene,
	// which is how an acceptance run compares the two paths without rebuilding.
	if (!bSurfaceCacheGiEnvRead)
	{
		bSurfaceCacheGiEnvRead = true;
		// `_dupenv_s` (not `getenv`): the CRT deprecates the latter with C4996, and this project builds at
		// /W4 with warnings as the gate. The CI / A-B hook is checked ONCE per process.
		char*  Value  = nullptr;
		size_t Length = 0;
		if (_dupenv_s(&Value, &Length, "MAHO_SURFACE_CACHE_GI") == 0 && Value != nullptr)
		{
			bSurfaceCacheGiSwitch = !(Value[0] == '0' && Value[1] == '\0');
			free(Value);
			MAHO_LOG_INFO("SceneRenderer", "SurfaceCache GI switch set by MAHO_SURFACE_CACHE_GI={}",
				bSurfaceCacheGiSwitch ? "1" : "0");
		}
	}

	// Re-probed every frame: a hot-plugged / hot-unplugged plugin is picked up with no cached pointer.
	SurfaceCache = Maho::GetSurfaceCache();
	if (SurfaceCache == nullptr)
	{
		if (Driven != nullptr)
		{
			Driven->SetSurfaceCacheGiEnabled(false);
			Driven->SetSurfaceCacheGi({});
		}
		return;
	}

	const Maho::IRenderKitService* const Kit = Maho::GetRenderKit();
	const bool bHdr = (Kit != nullptr) && Kit->IsHdrPipelineEnabled();
	if (!bHdr || !bSurfaceCacheGiSwitch)
	{
		PublishSurfaceCacheGi();
		return;
	}

	// The cache is initialized ONCE, lazily, at the first HDR frame: `Initialize` creates four atlases, the
	// card SSBO, the relight pipeline and the staging ring, so it belongs here (a frame boundary) and never
	// inside a pass.
	if (!SurfaceCache->IsInitialized())
	{
		Maho::FSurfaceCacheConfig Config{};
		// ── Gap #2 / 2.2: the INDUSTRIAL card budget, not the ten-object prototype one ────────────────
		//
		// `2048` texels is 1024 physical pages of `128` texels: enough for the 384 cards sixty-four box
		// objects project at the finest level, with the page pool's anti-thrash hysteresis left room to
		// breathe. The atlas is four textures of `2048^2` (albedo / normal / depth / radiance + a sky
		// cube), i.e. ~40 MiB at `Legacy` encoding -- which is the price of the hall's bounce.
		Config.AtlasSize               = 2048u;
		Config.MaxCards                = Maho::KSurfaceCacheMaxCards;
		// The relight slice is the channel's convergence rate: every card is refreshed every
		// `ceil(cards / slice)` frames. `32` refreshes the 384 cards of a full 64-object scene in twelve
		// frames (inside `--frames=25`) and refreshes the default scene's cards every two frames.
		Config.MaxRelightCardsPerFrame = 32u;
		// 32 cards x 256 tiles (a full-resolution `128` card is `16 x 16` tiles) is the dispatch bound the
		// relight budget implies; the list is nearest-bucket-first, so a truncation drops the far end.
		Config.MaxCardTilesPerFrame    = 8192u;
		Config.CaptureEncoding         = Maho::ESurfaceCacheCaptureEncodingType::Legacy;
		if (!SurfaceCache->Initialize(Config))
		{
			if (!bSurfaceCacheGiWarned)
			{
				bSurfaceCacheGiWarned = true;
				MAHO_LOG_WARN("SceneRenderer",
					"the SurfaceCache refused to initialize on this device: the hemisphere ambient stays");
			}
			return;
		}
	}
	Maho::ISceneMirror* const Mirror = Maho::GetSceneMirror();
	const std::shared_ptr<const Maho::FRenderSceneSnapshot> Snapshot =
		(Mirror != nullptr) ? Mirror->AcquireLatestSnapshot() : nullptr;
	if (!Snapshot)
	{
		return;
	}
	const Maho::FRenderSceneEnvironment& Environment = Mirror->GetEnvironment();

	// 1) LIGHTING: the sun / sky the relight integrates, pushed only when they really moved.
	Maho::FSurfaceCacheLightingParams Lighting;
	Lighting.SunDirection     = Environment.SunDirection.Normalized();
	// THE LAMBERTIAN `1 / PI`. `SurfaceCache.Relight` evaluates `Diffuse * SunColorHdr * NdotL` with no
	// division by `pi`, so feeding it the raw irradiance-scale sun makes every card's DIRECT term `3.14x`
	// brighter than the physically correct diffuse radiance -- the direct mathematical cause of the
	// `0.82` (211/255) local blow-out an imported scene showed wherever a card was hit. Dividing here
	// fixes the physics at the SOURCE and leaves the shader / CPU twin formulas bit-for-bit untouched
	// (which is what keeps the `MahoSandbox` and `--test-surface-cache-gi` twin assertions green).
	Lighting.SunColorHdr      = Environment.SunColor * (std::max)(Environment.SunIntensity, 0.0f)
		* (1.0f / Maho::KPi);
	Lighting.SkyAmbientColor  = Environment.SkyColor * (std::max)(Environment.SkyIntensity, 0.0f);
	// The single-bounce energy a matte surface really returns (`~0.12` of the received irradiance): the
	// old `0.15` was close, but the value is now tied to the same energy budget as `CardRadianceScale`.
	Lighting.BounceFactor     = 0.12f;
	Lighting.TemporalHysteresis = 1.0f;
	SurfaceCache->SetLightingParams(Lighting);

	// 2) SKY: the L2 bake, re-run only when the dome really changed (a static frame costs one comparison).
	const float SunDelta = (Environment.SunDirection - GiLastSunDirection).LengthSq();
	const float SkyDelta = (Environment.SkyColor - GiLastSkyColor).LengthSq();
	bGiSkyShDirty = bGiSkyShDirty || (SunDelta > 1.0e-6f) || (SkyDelta > 1.0e-6f)
		|| (std::fabs(Environment.SkyIntensity - GiLastSkyIntensity) > 1.0e-4f)
		|| (std::fabs(Environment.SunIntensity - GiLastSunIntensity) > 1.0e-4f);
	if (bGiSkyShDirty)
	{
		BakeSurfaceCacheSkySh(Environment);
		GiLastSunDirection = Environment.SunDirection;
		GiLastSkyColor     = Environment.SkyColor;
		GiLastSkyIntensity = Environment.SkyIntensity;
		GiLastSunIntensity = Environment.SunIntensity;
		// The cache's OWN `SkyCube` + `SkySh` follow the same dome, so the cards' relight kernel stops
		// falling back to the flat hemisphere constant the moment the sun / sky move.
		bGiSkyCubeBakePending = true;
	}

	// 3) SCENE: the incremental card registration (a static frame takes the `SameMatrix` fast path).
	SyncSurfaceCacheGiObjects(*Snapshot);

	// 3b) Gap #2 / 2.1: THE GLOBAL DISTANCE FIELD the relight's shadow masks trace.
	//
	// It has to exist before the `SurfaceCache.Relight` pass reads it, and it has to be scrolled to THIS
	// frame's camera before the compose loop runs -- which is why both happen here, at the frame's Setup
	// boundary, rather than inside any pass. `EnsureVoxelSdfInitialized` is idempotent (one textured
	// allocation per process) and `SyncVoxelSdfInstances` is O(the objects registered above).
	if (EnsureVoxelSdfInitialized())
	{
		SyncVoxelSdfInstances(Snapshot->Camera.Position);
	}
	// 3c) W3-R3: the two indirect-radiance channels. Both are published HERE because this is the one place
	// the clipmap is guaranteed scrolled to this frame's camera and the light table is this frame's; a probe
	// baked against last frame's lamps is a one-frame-stale chrome reflection nobody could explain.
	PublishReflectionProbes(Environment);
	PublishVoxelSdfAo();

	// 4) PUBLISH: what the draw pass reads. The pending uploads are recorded by the caller's graph.
	PublishSurfaceCacheGi();
	RecordSurfaceCacheGiUploads(RDG);
	// 5) THE SKY CUBE: the cache's own L2 SH (`BakeSkyCubeAndSH`), recorded into the same graph. It runs
	// AFTER the uploads only for readability -- the two passes share no resource.
	RecordSurfaceCacheSkyBake(RDG, Environment);
}
