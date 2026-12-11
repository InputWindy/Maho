/// @file
/// @brief The collision half of the import: the TWO-TIER triangle-mesh bake.
///
/// Tier 0 is EVERY structural / walkable surface on the map, baked before any prop and never evicted by
/// the triangle budget. The old single sorted loop spent the whole 2M budget on the 120k-triangle barrel
/// piles around the spawn, so every floor and stair past 30 m was skipped (`SkippedBudget = 7,644`) --
/// which is exactly why walking out of the spawn fell through the world. Structural meshes are cheap
/// (tens to hundreds of triangles each) yet cover 100% of the walkable area.
///
/// Tier 1 is the rest, by distance, using a 12-triangle oriented box proxy for a high-poly prop
/// (> 4,000 triangles). An oil-drum stack is 122k triangles; a box is a 10,000x cheaper collider that
/// still stops the capsule, and that is what lets every instance fit the 4M budget.
///
/// Two skips are deliberate and both are REPORTED rather than silent: a sky dome / world-sized backdrop
/// must never become collision (it would enclose the player in a sphere), and a sub-15 cm decoration
/// cannot be stood on and costs a BVH build per rivet.
///
/// WHY THERE ARE NO NAME TABLES HERE ANY MORE. This file used to classify by ASSET NAME: 29 substrings
/// (`floor`, `wall`, `stair`, ...) decided "structural" and 3 (`sky`, `cloud`, `backdrop`) decided "never
/// collide". That is a guess about data the artist already authored, and it was wrong for every asset
/// whose name happened not to contain one of the words (`SM_MezzanineRail_02` collided like a barrel,
/// a `SM_SkySphere` renamed by a localisation pass became solid). The compiled scene now carries the
/// AUTHORED collision surface per mesh / per instance -- a collision-trace flag, a simple-primitive count,
/// a `isBackdrop` statement and, when the compiler fitted one, a convex-box PROXY LIST -- so this file
/// only READS DECLARATIONS. The single geometric fallback left is the world-sized-extent test on a bundle
/// that predates the flags.
#include "ProjectImporterInternal.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace Maho
{
namespace ProjectImportDetail
{

using Maho::ProjectImport::FormatScalar;
using Maho::ProjectImport::KMaxPhysicsTriangles;
using Maho::ProjectImport::KMinPhysicsExtent;

namespace
{

/// @brief Case-insensitive ASCII equality (both sides are a short, closed vocabulary).
[[nodiscard]] bool EqualsNoCase(std::string_view Left, std::string_view Right) noexcept
{
	if (Left.size() != Right.size())
	{
		return false;
	}
	const auto Lower = [](char Character) noexcept
	{
		return static_cast<char>(std::tolower(static_cast<unsigned char>(Character)));
	};
	for (std::size_t Index = 0; Index < Left.size(); ++Index)
	{
		if (Lower(Left[Index]) != Lower(Right[Index]))
		{
			return false;
		}
	}
	return true;
}

/// @brief The ONE geometric fallback the bake keeps: a mesh larger than the streaming world itself.
///
/// The threshold is NOT a number invented here: `Maho::KWorldPartitionMaxRelativeOffset` is 8192 m
/// (`Plugins/World/WorldPartition/Public/WorldPartition/WorldPartitionTypes.h:39-40`, documented there as
/// "tile / 2" -- the largest relative offset the LWC tile keeps f32 millimetres at). A mesh whose OWN
/// local-space AABB is wider than half of the streamable world cannot be an object INSIDE that world:
/// it can only be a sky dome / cloud shell / matte painting whose authoring data did not reach this
/// bundle (an older conversion that carries no `isBackdrop`). It is a fallback for exactly that case and
/// it fires on nothing legitimate: the converted factory's widest mesh is 145 m and its sky sphere 82 m.
[[nodiscard]] bool IsWorldSizedBackdrop(const Maho::FStaticMeshAsset& Asset) noexcept
{
	const Maho::FVec3 Extent  = Asset.BoundsMax - Asset.BoundsMin;
	const float       Widest  = (std::max)(Extent.X, (std::max)(Extent.Y, Extent.Z));
	return static_cast<double>(Widest) > Maho::KWorldPartitionMaxRelativeOffset;
}

/// @brief The 12 triangles of a box built from its 8 corner points (CCW front, the engine's winding).
///
/// Corner `i` is `(x: i & 1, y: i & 2, z: i & 4)`, i.e. `0` is `(min, min, min)` and `7` is `(max, max,
/// max)`. The ONE table is shared by the authored-proxy bake and the high-poly AABB proxy, so the two
/// collider shapes can never drift apart.
constexpr std::uint32_t KBoxProxyIndices[36] = {
	0, 1, 3, 0, 3, 2, 4, 6, 7, 4, 7, 5, 0, 2, 6, 0, 6, 4,
	1, 5, 7, 1, 7, 3, 0, 4, 5, 0, 5, 1, 2, 3, 7, 2, 7, 6 };

/// @brief Appends the 8 world-space corners of a LOCAL box transformed by `Model`.
///
/// The corners are transformed one by one rather than the AABB transform, because a rotated instance
/// needs the box's ORIENTED volume: transforming `min` / `max` alone would give the axis-aligned bound of
/// the rotated box, which over-covers a 45 degrees placed crate by up to sqrt(3) on every axis. This is
/// the exact shape the author declared, rotated exactly as the mesh is drawn.
inline void AppendTransformedBoxCorners(const Maho::FMat4& Model, const Maho::FVec3& LocalMin,
	const Maho::FVec3& LocalMax, std::vector<Maho::FVec3>& Out)
{
	for (std::uint32_t Corner = 0; Corner < 8u; ++Corner)
	{
		const Maho::FVec3 Local{ (Corner & 1u) ? LocalMax.X : LocalMin.X,
			(Corner & 2u) ? LocalMax.Y : LocalMin.Y,
			(Corner & 4u) ? LocalMax.Z : LocalMin.Z };
		Out.push_back(Maho::FVec3{
			Model.At(0, 0) * Local.X + Model.At(1, 0) * Local.Y + Model.At(2, 0) * Local.Z + Model.At(3, 0),
			Model.At(0, 1) * Local.X + Model.At(1, 1) * Local.Y + Model.At(2, 1) * Local.Z + Model.At(3, 1),
			Model.At(0, 2) * Local.X + Model.At(1, 2) * Local.Y + Model.At(2, 2) * Local.Z + Model.At(3, 2) });
	}
}

/// @brief `true` when this instance must be collided from its AUTHORED proxy boxes.
///
/// Two declarations must agree for that: the mesh has to CARRY proxies (the compiler fitted a convex box
/// decomposition), and its collision trace flag must not say the triangle soup is what queries use. A
/// mesh declared `ComplexAsSimple` explicitly states that its simple shapes are IGNORED, so honouring its
/// proxies would be the importer overruling the author with the author's own other field.
[[nodiscard]] bool HasUsableAuthoredProxies(const Maho::FProjectInstanceDesc& Instance,
	const Maho::FProjectMeshDesc* MeshDesc) noexcept
{
	return (MeshDesc != nullptr) && !MeshDesc->CollisionProxies.empty()
		&& Instance.CollisionType != Maho::EProjectCollisionType::ComplexAsSimple;
}

/// @brief Maps the compiler's `semanticSurfaceType` onto the engine's seven physical surface families.
///
/// One table, one rule: an exact (case-insensitive) match against the DCC's closed vocabulary
/// (`SEMANTIC_SURFACE_TYPES`: `Concrete`, `PaintedMetal`, `BareMetal`, `Wood`, `Stone`, `Glass`,
/// `Fabric`, `Foliage`, `Terrain`, `Water`, `Emissive`, `Plastic`, `Decal`). It is the author's own
/// statement about the surface, so it is consulted BEFORE every derived signal.
///
/// Three collapses are deliberate and they are the whole distance between a 13-value authoring vocabulary
/// and the seven families this engine's physics owns (`ESurfaceType`):
///   - `PaintedMetal` / `BareMetal` are both `Metal` -- paint does not change what an impact sounds like;
///   - `Stone` is `Concrete` -- the engine has one masonry family, and inventing a second ordinal would
///     change a FROZEN ABI for a footstep nuance;
///   - `Foliage` / `Terrain` are `Dirt` -- the engine has no foliage family; both are "the ground you walk
///     on", which is exactly the family `Dirt` names;
///   - `Fabric` / `Emissive` / `Plastic` / `Decal` are `Concrete` -- cloth, a lamp lens, a plastic shell and
///     a painted marking have no specialised impact response here, and `Concrete` is the engine's neutral
///     default (the same answer every unannotated surface has always received).
///
/// @return `false` when the name is empty or outside the vocabulary (the caller then falls back).
[[nodiscard]] bool TrySurfaceTypeFromSemanticName(std::string_view Name, ESurfaceType& Out) noexcept
{
	if (Name.empty())
	{
		return false;
	}
	struct FSemanticSurfaceMapping
	{
		std::string_view Name;
		ESurfaceType     SurfaceType;
	};
	static constexpr FSemanticSurfaceMapping KMapping[] = {
		{ "concrete", ESurfaceType::Concrete },
		{ "paintedmetal", ESurfaceType::Metal },
		{ "baremetal", ESurfaceType::Metal },
		{ "wood", ESurfaceType::Wood },
		{ "stone", ESurfaceType::Concrete },
		{ "glass", ESurfaceType::Glass },
		{ "fabric", ESurfaceType::Concrete },
		{ "foliage", ESurfaceType::Dirt },
		{ "terrain", ESurfaceType::Dirt },
		{ "water", ESurfaceType::Water },
		{ "emissive", ESurfaceType::Concrete },
		{ "plastic", ESurfaceType::Concrete },
		{ "decal", ESurfaceType::Concrete },
	};
	for (const FSemanticSurfaceMapping& Entry : KMapping)
	{
		if (EqualsNoCase(Name, Entry.Name))
		{
			Out = Entry.SurfaceType;
			return true;
		}
	}
	return false;
}

/// @brief The physics surface a resolved material implies (default: `Concrete`).
///
/// The bake used to stamp `ESurfaceType::Concrete` on every triangle mesh, i.e. the whole factory --
/// steel gantries, window glass, the water surface -- behaved as concrete: one footstep, one impact
/// decal, one friction value, and a river a bullet sparks off. It then swung to the opposite failure and
/// GUESSED the surface from the material's NAME (a vendor prefix, a `window` substring, "does it contain
/// metal"), which is a substring table approximating data the author already wrote and which
/// mis-classified every asset whose name did not happen to carry one of the words.
///
/// The resolution order below is now strictly "declared data first, derived data second":
///   1. the compiler's EXPLICIT `semanticSurfaceType` (see `TrySurfaceTypeFromSemanticName`);
///   2. the SHADING MODEL, which is engine-native author data rather than a name (a `WaterOptical` surface
///      IS water, an explicitly authored `TranslucentGlass` surface IS glass);
///   3. the PBR METALLIC channel (a `>= 0.6` metalness is a metal surface whatever it is called).
/// Anything that says nothing stays `Concrete`, which is the engine's own default.
[[nodiscard]] ESurfaceType SurfaceTypeFromMaterial(const FProjectMaterialDesc* Material) noexcept
{
	if (Material == nullptr)
	{
		return ESurfaceType::Concrete;
	}

	// 1. The DECLARED semantic surface. This is the author's statement and nothing overrides it.
	if (ESurfaceType DeclaredSurface{}; TrySurfaceTypeFromSemanticName(Material->SemanticSurfaceType,
			DeclaredSurface))
	{
		return DeclaredSurface;
	}

	// 2. The shading model. The ordinals are `EShadingModelType` / `EGPUDrivenShadingModelType`, realigned
	//    by Gap #1 / 1.1: `WaterOptical` is `3`, `TranslucentGlass` is `4` and `Unlit` is `5`.
	if (Material->ShadingModelType == 3u) // `WaterOptical`
	{
		return ESurfaceType::Water;
	}
	if (Material->ShadingModelType == 4u) // `TranslucentGlass`
	{
		// An explicitly authored glass surface is glass whatever its blend mode says.
		return ESurfaceType::Glass;
	}
	if (Material->ShadingModelType == 5u && Material->BlendModeType >= 2u) // Unlit + a blended mode
	{
		// An unlit blended surface is a pane of glass far more often than it is anything else.
		return ESurfaceType::Glass;
	}

	// 3. The PBR channel: a genuinely metallic surface is a metal.
	if (Material->Metallic >= 0.6f)
	{
		return ESurfaceType::Metal;
	}
	return ESurfaceType::Concrete;
}

} // namespace

void FProjectImporterModule::BakePhysics()
{
	Maho::FProjectImportResult& Result = *ActiveResult;
	Maho::FProjectManifest&     Manifest = Result.Manifest;
	Maho::FProjectImportStats&  Stats    = Result.Stats;
	std::vector<Maho::FProjectCheck>& Checks = Result.Checks;
	const FImportServices Services = ResolveServices();

	if (Services.Physics == nullptr)
	{
		Fail("physics service present", "IPhysicsService was not resolved");
		return;
	}
	std::vector<Maho::FVec3>   WorldPositions;
	std::size_t                Registered  = 0;
	std::size_t                SkippedTiny = 0;
	std::size_t                SkippedBudget = 0;
	std::size_t                SkippedBackdrop = 0;
	std::size_t                SkippedNoCollision = 0;
	std::size_t                SkippedBlockout = 0;
	// The ceiling is enforced against THIS loop's own accumulated triangle count. It used to read
	// `Stats.PhysicsTriangleCount`, which is only written after the loop, so the guard could never fire
	// and a pathological world baked in full while claiming to be bounded.
	std::uint64_t              BakedTriangles = 0;
	// Sort instances by proximity to the playable origin (first PlayerStart, else world centre)
	// BEFORE enforcing the triangle ceiling, so a 10,000-instance factory always bakes the floors,
	// walls and machinery around the player first instead of filling the budget with far-away
	// background towers that happened to sort earlier alphabetically!
	const Maho::FVec3 BakeFocus = Manifest.PlayerStarts.empty()
		? (Manifest.BoundsMin + Manifest.BoundsMax) * 0.5f
		: Manifest.PlayerStarts.front().Position;
	std::vector<std::size_t> BakeOrder(Manifest.Instances.size());
	for (std::size_t Index = 0; Index < BakeOrder.size(); ++Index)
	{
		BakeOrder[Index] = Index;
	}
	std::sort(BakeOrder.begin(), BakeOrder.end(),
		[&Manifest, &BakeFocus](std::size_t Left, std::size_t Right)
		{
			const float DistL = (Manifest.Instances[Left].Position - BakeFocus).LengthSq();
			const float DistR = (Manifest.Instances[Right].Position - BakeFocus).LengthSq();
			return (DistL != DistR) ? (DistL < DistR) : (Left < Right);
		});

	// ── TWO-TIER BAKE ────────────────────────────────────────────────────────────────────────
	//
	// Tier 0 is EVERY structural / walkable surface on the map, baked before any prop and never
	// evicted by the triangle budget. The old single sorted loop spent the whole 2M budget on the
	// 120k-triangle barrel piles around the spawn, so every floor and stair past 30 m was skipped
	// (`SkippedBudget = 7,644`) -- which is exactly why walking out of the spawn fell through the
	// world. Structural meshes are cheap (tens to hundreds of triangles each) yet cover 100% of the
	// walkable area.
	//
	// Tier 1 is the rest, by distance, using a 12-triangle oriented box proxy for a high-poly prop
	// (> 4,000 triangles). An oil-drum stack is 122k triangles; a box is a 10,000x cheaper collider
	// that still stops the capsule, and that is what lets every instance fit the 4M budget.
	std::vector<char> bBaked(Manifest.Instances.size(), 0);

	// ── ONE classification pass: does this instance become collision AT ALL? ─────────────────────
	//
	// Four reasons to skip, each of them a FLAG or a cost bound -- no asset name is consulted:
	//   1. `bBackdrop` -- the author states this mesh/instance never needs collision;
	//   2. `CollisionType == NoCollision` -- the compiled mesh carries no collision body at all;
	//   3. the leftover EDITOR white box (an existing data flag, unchanged);
	//   4. the one geometric fallback, see `IsWorldSizedBackdrop`.
	//
	// Why a pass of its own instead of the old per-tier `if`: the two tiers used to repeat the same
	// backdrop/blockout test and the Tier 1 copy also incremented a counter the Tier 0 copy did not, so
	// the report could disagree with the bake. Each reason is now counted exactly once, in one place.
	std::vector<char> bHasCollision(Manifest.Instances.size(), 0);
	for (std::size_t Index = 0; Index < Manifest.Instances.size(); ++Index)
	{
		const Maho::FProjectInstanceDesc& Instance = Manifest.Instances[Index];
		const auto MeshIt = CpuMeshes.find(Instance.MeshId);
		if (MeshIt == CpuMeshes.end())
		{
			continue;
		}
		const Maho::FStaticMeshAsset& Asset = MeshIt->second;
		if (Asset.Positions.empty() || Asset.Indices.size() < 3)
		{
			continue;
		}
		if (Instance.bBackdrop || IsWorldSizedBackdrop(Asset))
		{
			++SkippedBackdrop;
			continue;
		}
		if (Instance.CollisionType == Maho::EProjectCollisionType::NoCollision)
		{
			++SkippedNoCollision;
			continue;
		}
		if (Instance.bBlockout)
		{
			++SkippedBlockout;
			continue;
		}
		bHasCollision[Index] = 1;
	}

	// ── The material table the surface mapping reads (built ONCE, not per instance) ──────────────
	//
	// `SurfaceTypeFromMaterial` is the importer's only translation from authored material semantics to the
	// engine's seven `ESurfaceType` values, and doing the lookup through a map keeps a 8k-instance bake from
	// re-scanning 450 materials per instance.
	std::unordered_map<std::string, const Maho::FProjectMaterialDesc*> MaterialsById;
	MaterialsById.reserve(Manifest.Materials.size() * 2u + 1u);
	for (const Maho::FProjectMaterialDesc& Material : Manifest.Materials)
	{
		MaterialsById.emplace(Material.MaterialId, &Material);
	}
	const auto SurfaceTypeOf = [&MaterialsById](const Maho::FProjectInstanceDesc& Instance) noexcept
	{
		for (const std::string& MaterialId : Instance.MaterialIds)
		{
			const auto It = MaterialsById.find(MaterialId);
			if (It != MaterialsById.end())
			{
				return SurfaceTypeFromMaterial(It->second);
			}
		}
		return ESurfaceType::Concrete;
	};

	// ── The mesh records the authored-proxy lookup reads (built ONCE, not per instance) ────────────
	//
	// `manifests[].meshes[].collisionProxies` is the compiler's convex-box decomposition. The bake needs
	// it per INSTANCE, and an 8k-instance level must not re-scan 500 mesh records for every one of them.
	std::unordered_map<std::string, const Maho::FProjectMeshDesc*> MeshesById;
	MeshesById.reserve(Manifest.Meshes.size() * 2u + 1u);
	for (const Maho::FProjectMeshDesc& Mesh : Manifest.Meshes)
	{
		MeshesById.emplace(Mesh.MeshId, &Mesh);
	}
	const auto FindMeshDesc = [&MeshesById](const std::string& MeshId) noexcept
		-> const Maho::FProjectMeshDesc*
	{
		const auto It = MeshesById.find(MeshId);
		return (It != MeshesById.end()) ? It->second : nullptr;
	};
	// How many instances were collided from their AUTHORED proxies instead of their triangle soup. It is
	// reported, because "the author declared simple collision and the bake ignored it" is a defect that a
	// frame can only hint at.
	std::size_t ProxiedInstances = 0;

	const auto BakeInstance = [&](std::size_t OrderIdx, bool bProxy) -> bool
	{
		const Maho::FProjectInstanceDesc& Instance = Manifest.Instances[OrderIdx];
		const auto MeshIt = CpuMeshes.find(Instance.MeshId);
		if (MeshIt == CpuMeshes.end())
		{
			return false;
		}
		const Maho::FStaticMeshAsset& Asset = MeshIt->second;
		if (Asset.Positions.empty() || Asset.Indices.size() < 3)
		{
			return false;
		}
		const Maho::FMat4 Model = Maho::FMat4::MakeTRS(Instance.Position, Instance.RotationEuler,
			Instance.Scale);

		// ── The AUTHORED collision proxies, when the compiler declared any ────────────────────────────
		//
		// This is the ONE case where the importer must NOT derive a collider: the author fitted a convex
		// box decomposition to this mesh (`op.mesh.build_collision_proxies`), and re-deriving one from the
		// triangle soup would replace an authored, cheap, gameplay-correct shape with a 120 000-triangle
		// BVH that stops the capsule in different places. So the proxies REPLACE the soup for every
		// instance of this mesh.
		//
		// ALL boxes of one instance go into ONE triangle mesh, not one mesh per box: they share a surface
		// type and a transform, three BVH roots for three boxes of the same crate would triple the
		// service's mesh count for nothing, and "one instance = one collider" is what a query result
		// should report. Each box is still EXACT (see `AppendTransformedBoxCorners`): its own 8 corners
		// transformed by the instance matrix, so a rotated instance collides as its ORIENTED volume
		// instead of the axis-aligned bound of it.
		if (const Maho::FProjectMeshDesc* const MeshDesc = FindMeshDesc(Instance.MeshId);
			HasUsableAuthoredProxies(Instance, MeshDesc))
		{
			std::vector<Maho::FVec3>   ProxyPositions;
			std::vector<std::uint32_t> ProxyIndices;
			ProxyPositions.reserve(MeshDesc->CollisionProxies.size() * 8u);
			ProxyIndices.reserve(MeshDesc->CollisionProxies.size() * 36u);
			for (const Maho::FProjectBoxProxy& Proxy : MeshDesc->CollisionProxies)
			{
				const std::uint32_t BaseVertex = static_cast<std::uint32_t>(ProxyPositions.size());
				AppendTransformedBoxCorners(Model, Proxy.Min, Proxy.Max, ProxyPositions);
				for (const std::uint32_t Corner : KBoxProxyIndices)
				{
					ProxyIndices.push_back(BaseVertex + Corner);
				}
			}
			Maho::FPhysicsTriangleMeshDesc Desc;
			Desc.WorldPositions = std::span<const Maho::FVec3>(ProxyPositions.data(), ProxyPositions.size());
			Desc.Indices        = std::span<const std::uint32_t>(ProxyIndices.data(), ProxyIndices.size());
			Desc.SurfaceType    = SurfaceTypeOf(Instance);
			const Maho::FPhysicsMeshHandle Handle = Services.Physics->AddStaticTriangleMesh(Desc);
			if (!Handle.IsValid())
			{
				return false;
			}
			OwnedPhysicsMeshes.push_back(Handle);
			++Registered;
			++ProxiedInstances;
			BakedTriangles += static_cast<std::uint64_t>(ProxyIndices.size() / 3u);
			return true;
		}

		std::vector<Maho::FVec3>   ProxyPositions;
		std::vector<std::uint32_t> ProxyIndices;
		std::span<const Maho::FVec3>       Positions;
		std::span<const std::uint32_t>     Indices;
		if (bProxy)
		{
			// The instance's exact world-space ORIENTED box: the asset AABB transformed by the
			// instance matrix. Eight corners + 12 triangles replace the whole high-poly mesh.
			ProxyPositions.reserve(8);
			AppendTransformedBoxCorners(Model, Asset.BoundsMin, Asset.BoundsMax, ProxyPositions);
			ProxyIndices.assign(std::begin(KBoxProxyIndices), std::end(KBoxProxyIndices));
			Positions = std::span<const Maho::FVec3>(ProxyPositions.data(), ProxyPositions.size());
			Indices   = std::span<const std::uint32_t>(ProxyIndices.data(), ProxyIndices.size());
		}
		else
		{
			WorldPositions.clear();
			WorldPositions.reserve(Asset.Positions.size());
			for (const Maho::FVec3& Position : Asset.Positions)
			{
				WorldPositions.push_back(Maho::FVec3{
					Model.At(0, 0) * Position.X + Model.At(1, 0) * Position.Y
						+ Model.At(2, 0) * Position.Z + Model.At(3, 0),
					Model.At(0, 1) * Position.X + Model.At(1, 1) * Position.Y
						+ Model.At(2, 1) * Position.Z + Model.At(3, 1),
					Model.At(0, 2) * Position.X + Model.At(1, 2) * Position.Y
						+ Model.At(2, 2) * Position.Z + Model.At(3, 2),
				});
			}
			Positions = std::span<const Maho::FVec3>(WorldPositions.data(), WorldPositions.size());
			Indices   = std::span<const std::uint32_t>(Asset.Indices.data(), Asset.Indices.size());
		}

		Maho::FPhysicsTriangleMeshDesc Desc;
		Desc.WorldPositions = Positions;
		Desc.Indices        = Indices;
		// The material's own semantics, not a blanket `Concrete`: steel / glass / water / wood are what the
		// authored surface says they are, and an unannotated surface still falls back to `Concrete`.
		Desc.SurfaceType    = SurfaceTypeOf(Instance);
		const Maho::FPhysicsMeshHandle Handle = Services.Physics->AddStaticTriangleMesh(Desc);
		if (!Handle.IsValid())
		{
			return false;
		}
		OwnedPhysicsMeshes.push_back(Handle);
		++Registered;
		BakedTriangles += static_cast<std::uint64_t>(Indices.size() / 3u);
		return true;
	};

	// Tier 0: structural surfaces first, at ANY distance, and never budget-skipped.
	//
	// An instance whose mesh declares AUTHORED collision proxies belongs here unconditionally: the proxies
	// are the author's own simple collision, they cost 12 triangles each, and they are the shapes a player
	// is supposed to be stopped by -- so a budget has no business deciding whether they exist.
	for (const std::size_t OrderIdx : BakeOrder)
	{
		if (bHasCollision[OrderIdx] == 0)
		{
			continue;
		}
		const Maho::FProjectInstanceDesc& Instance = Manifest.Instances[OrderIdx];
		const auto MeshIt = CpuMeshes.find(Instance.MeshId);
		if (MeshIt == CpuMeshes.end())
		{
			continue;
		}
		const Maho::FProjectMeshDesc* const MeshDesc = FindMeshDesc(Instance.MeshId);
		if (!HasUsableAuthoredProxies(Instance, MeshDesc)
			&& !IsStructuralInstance(Instance, MeshIt->second))
		{
			continue;
		}
		bBaked[OrderIdx] = BakeInstance(OrderIdx, false) ? 1 : 0;
	}

	// Tier 1: props by distance; a high-poly prop becomes a 12-triangle OBB proxy.
	for (const std::size_t OrderIdx : BakeOrder)
	{
		if (bBaked[OrderIdx] != 0 || bHasCollision[OrderIdx] == 0)
		{
			continue;
		}
		const Maho::FProjectInstanceDesc& Instance = Manifest.Instances[OrderIdx];
		const auto MeshIt = CpuMeshes.find(Instance.MeshId);
		if (MeshIt == CpuMeshes.end())
		{
			continue;
		}
		const Maho::FStaticMeshAsset& Asset = MeshIt->second;
		// DECORATIVE GREEBLE: a screw, a bolt, a decal plane, a 10 cm rivet. None can be stood on,
		// none can block a 1.8 m capsule, and each costs a BVH build. The cut is on the mesh's OWN
		// local extent, scaled, so a 12 cm nut blown up to 2 m still collides.
		{
			const Maho::FVec3 LocalExtent = Asset.BoundsMax - Asset.BoundsMin;
			const float Widest = (std::max)(LocalExtent.X * std::fabs(Instance.Scale.X),
				(std::max)(LocalExtent.Y * std::fabs(Instance.Scale.Y),
					LocalExtent.Z * std::fabs(Instance.Scale.Z)));
			if (Widest < KMinPhysicsExtent)
			{
				++SkippedTiny;
				continue;
			}
		}
		const std::uint64_t Triangles = static_cast<std::uint64_t>(Asset.Indices.size() / 3u);
		// A prop that does not fit the remaining triangle budget is demoted to its 12-triangle OBB
		// proxy instead of being skipped. Tier 0 (the whole map's structural surfaces) is baked
		// unconditionally and can already sit above the nominal ceiling; that is exactly the case the
		// proxy exists for -- 12 triangles per remaining prop always fit, so `SkippedBudget` is 0 and
		// every object the player can bump into is collidable.
		const bool bProxy = Triangles > KPhysicsProxyTriangleThreshold
			|| (BakedTriangles + Triangles >= KMaxPhysicsTriangles);
		(void)BakeInstance(OrderIdx, bProxy);
	}
	Stats.PhysicsSkippedTiny   = static_cast<std::uint32_t>(SkippedTiny);
	Stats.PhysicsSkippedBudget = static_cast<std::uint32_t>(SkippedBudget);
	Stats.PhysicsMeshCount     = static_cast<std::uint32_t>(Services.Physics->GetTriangleMeshCount());
	Stats.PhysicsTriangleCount = static_cast<std::uint64_t>(Services.Physics->GetTotalTriangleCount());
	(void)Registered;
	// Every skip is REPORTED with its own reason, so "my floor has no collision" is answerable from the
	// check row instead of from a screenshot: `backdrop` = the author said never collide (or the mesh is
	// larger than the streamable world), `noCollision` = the compiled mesh has no collision body,
	// `blockout` = the leftover editor volume, `tiny` = below the decorative cut. `proxied` is the opposite
	// statement -- how many instances the bake collided from the author's OWN proxy boxes -- and it is
	// printed on its own line so a bundle that ships proxies and a bundle that ships none are
	// distinguishable without reading the manifest by hand.
	MAHO_LOG_INFO("ProjectImporter",
		"collision: {} physics mesh(es) registered ({} instance(s) from AUTHORED proxy boxes, {} from "
		"triangulated geometry), {} triangle(s)",
		Stats.PhysicsMeshCount, ProxiedInstances, Registered - ProxiedInstances,
		static_cast<unsigned long long>(Stats.PhysicsTriangleCount));
	if (SkippedTiny > 0u || SkippedBudget > 0u || SkippedBackdrop > 0u || SkippedNoCollision > 0u
		|| SkippedBlockout > 0u)
	{
		Checks.push_back(Maho::FProjectCheck{ Stats.PhysicsMeshCount > 0u && Stats.PhysicsTriangleCount > 0u,
			"physics bake: " + std::to_string(SkippedTiny) + " sub-"
				+ FormatScalar(KMinPhysicsExtent) + "m decorative mesh(es) skipped, "
				+ std::to_string(SkippedBudget) + " far instance(s) capped by the "
				+ std::to_string(KMaxPhysicsTriangles) + "-triangle budget, "
				+ std::to_string(SkippedBackdrop) + " authored backdrop(s) skipped, "
				+ std::to_string(SkippedNoCollision) + " mesh(es) with no collision body, "
				+ std::to_string(SkippedBlockout) + " editor blockout volume(s), "
				+ std::to_string(ProxiedInstances) + " instance(s) baked from authored collision proxies" });
	}
}

/// @brief Tier 0 test: the compiler's own simple-collision declaration says this mesh is architecture.
///
/// This replaces the 29-substring name table AND the ">= 2 m span" guess that used to define Tier 0. The
/// question the bake is really asking is "did the author expect the player to walk on / bump into this as
/// architecture?", and the compiled scene answers it in data: a mesh that declares simple-collision
/// primitives is one whose AUTHOR drew them, and its collision-trace flag decides whether those shapes are
/// what queries use (`ComplexAsSimple` says the simple shapes are IGNORED, which makes such a mesh a prop by
/// the author's own statement).
///
/// An instance whose mesh declares explicit `collisionProxies` never reaches this test: it is baked from
/// those boxes in Tier 0 unconditionally (see `BakePhysics`).
///
/// The triangle ceiling is a COST bound and stays: a Tier 0 mesh is never evicted by the physics triangle
/// budget, so one that cannot fit that budget keeps its Tier 1 OBB proxy instead of being baked whole.
[[nodiscard]] bool FProjectImporterModule::IsStructuralInstance(const Maho::FProjectInstanceDesc& Instance,
	const Maho::FStaticMeshAsset& Asset) noexcept
{
	if (Instance.CollisionPrimitiveCount == 0u)
	{
		return false;
	}
	if (Instance.CollisionType == Maho::EProjectCollisionType::NoCollision
		|| Instance.CollisionType == Maho::EProjectCollisionType::ComplexAsSimple)
	{
		return false;
	}
	const std::uint64_t Triangles = static_cast<std::uint64_t>(Asset.Indices.size() / 3u);
	return Triangles <= KPhysicsProxyTriangleThreshold;
}

} // namespace ProjectImportDetail
} // namespace Maho