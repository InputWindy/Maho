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
/// a `SM_SkySphere` renamed by a localisation pass became solid). The manifest now carries the AUTHORED
/// collision surface per mesh / per instance -- UE's `ECollisionTraceFlag`, its `BodySetup::AggGeom`
/// element count and `bNeverNeedsCookedCollisionData` -- so this file only READS FLAGS. The single
/// geometric fallback left is the world-sized-extent test on a bundle that predates the flags.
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

/// @brief Case-insensitive substring test (`Haystack` is searched for `Needle`, both ASCII).
[[nodiscard]] bool ContainsNoCase(std::string_view Haystack, std::string_view Needle) noexcept
{
	if (Needle.empty() || Needle.size() > Haystack.size())
	{
		return false;
	}
	const auto Lower = [](char Character) noexcept
	{
		return static_cast<char>(std::tolower(static_cast<unsigned char>(Character)));
	};
	for (std::size_t Start = 0; Start + Needle.size() <= Haystack.size(); ++Start)
	{
		std::size_t Offset = 0;
		while (Offset < Needle.size() && Lower(Haystack[Start + Offset]) == Lower(Needle[Offset]))
		{
			++Offset;
		}
		if (Offset == Needle.size())
		{
			return true;
		}
	}
	return false;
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

/// @brief The physics surface the material's AUTHORED semantics imply (default: `Concrete`).
///
/// The bake used to stamp `ESurfaceType::Concrete` on every triangle mesh, i.e. the whole factory --
/// steel gantries, window glass, the water surface -- behaved as concrete: one footstep, one impact
/// decal, one friction value, and a river a bullet sparks off. The material the artist assigned already
/// answers the question, so this reads it in order of how strongly it speaks:
///   1. the SHADING MODEL (a `Water` model IS water, a `SubsurfaceFoliage` model is ground),
///   2. the MATERIAL NAME (the exporter carries UE's names, which are semantic: `M_Glass_*`,
///      `M_MetalRailing`, `M_WoodPlank`, ...),
///   3. the PBR METALLIC channel (a `>= 0.6` metalness is a metal surface whatever it is called).
/// Anything that says nothing stays `Concrete`, which is the engine's own default.
[[nodiscard]] ESurfaceType SurfaceTypeFromMaterial(const FProjectMaterialDesc* Material) noexcept
{
	if (Material == nullptr)
	{
		return ESurfaceType::Concrete;
	}

	// 1. The shading model. The ordinals are `EShadingModelType` / `EGPUDrivenShadingModelType` and were
	//    REALIGNED by Gap #1 / 1.1: `WaterOptical` is `3` (it was `4` when `GPUDriven` used a private 5-value
	//    numbering), `TranslucentGlass` is `4` and `Unlit` is `5`.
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

	// 2. The name.
	const std::string_view Name = Material->Name;
	if (ContainsNoCase(Name, "glass") || ContainsNoCase(Name, "window") || ContainsNoCase(Name, "glazing"))
	{
		return ESurfaceType::Glass;
	}
	if (ContainsNoCase(Name, "water") || ContainsNoCase(Name, "river") || ContainsNoCase(Name, "pool")
		|| ContainsNoCase(Name, "ocean") || ContainsNoCase(Name, "lake"))
	{
		return ESurfaceType::Water;
	}
	if (ContainsNoCase(Name, "wood") || ContainsNoCase(Name, "plank") || ContainsNoCase(Name, "timber")
		|| ContainsNoCase(Name, "bamboo") || ContainsNoCase(Name, "board"))
	{
		return ESurfaceType::Wood;
	}
	if (ContainsNoCase(Name, "rubber") || ContainsNoCase(Name, "tire") || ContainsNoCase(Name, "tyre"))
	{
		return ESurfaceType::Rubber;
	}
	if (ContainsNoCase(Name, "metal") || ContainsNoCase(Name, "steel") || ContainsNoCase(Name, "iron")
		|| ContainsNoCase(Name, "chrome") || ContainsNoCase(Name, "alumin") || ContainsNoCase(Name, "brass")
		|| ContainsNoCase(Name, "copper"))
	{
		return ESurfaceType::Metal;
	}
	if (ContainsNoCase(Name, "dirt") || ContainsNoCase(Name, "soil") || ContainsNoCase(Name, "sand")
		|| ContainsNoCase(Name, "ground") || ContainsNoCase(Name, "grass") || ContainsNoCase(Name, "mud")
		|| ContainsNoCase(Name, "gravel"))
	{
		return ESurfaceType::Dirt;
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
	//   1. `bBackdrop` -- the author states this mesh/instance never needs collision
	//      (`UBodySetup::bNeverNeedsCookedCollisionData` / the actor's own NoCollision profile);
	//   2. `CollisionType == NoCollision` -- the mesh asset carries no `UBodySetup` at all
	//      (UE's own answer for "this mesh has no collision body", `BodySetupEnums.h:10-21`);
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

		std::vector<Maho::FVec3>   ProxyPositions;
		std::vector<std::uint32_t> ProxyIndices;
		std::span<const Maho::FVec3>       Positions;
		std::span<const std::uint32_t>     Indices;
		if (bProxy)
		{
			// The instance's exact world-space ORIENTED box: the asset AABB transformed by the
			// instance matrix. Eight corners + 12 triangles replace the whole high-poly mesh.
			ProxyPositions.reserve(8);
			for (std::uint32_t Corner = 0; Corner < 8u; ++Corner)
			{
				const Maho::FVec3 Local{ (Corner & 1u) ? Asset.BoundsMax.X : Asset.BoundsMin.X,
					(Corner & 2u) ? Asset.BoundsMax.Y : Asset.BoundsMin.Y,
					(Corner & 4u) ? Asset.BoundsMax.Z : Asset.BoundsMin.Z };
				ProxyPositions.push_back(Maho::FVec3{
					Model.At(0, 0) * Local.X + Model.At(1, 0) * Local.Y + Model.At(2, 0) * Local.Z
						+ Model.At(3, 0),
					Model.At(0, 1) * Local.X + Model.At(1, 1) * Local.Y + Model.At(2, 1) * Local.Z
						+ Model.At(3, 1),
					Model.At(0, 2) * Local.X + Model.At(1, 2) * Local.Y + Model.At(2, 2) * Local.Z
						+ Model.At(3, 2) });
			}
			static constexpr std::uint32_t KBoxIndices[36] = {
				0, 1, 3, 0, 3, 2, 4, 6, 7, 4, 7, 5, 0, 2, 6, 0, 6, 4,
				1, 5, 7, 1, 7, 3, 0, 4, 5, 0, 5, 1, 2, 3, 7, 2, 7, 6 };
			ProxyIndices.assign(std::begin(KBoxIndices), std::end(KBoxIndices));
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
		if (!IsStructuralInstance(Instance, MeshIt->second))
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
	// larger than the streamable world), `noCollision` = the mesh has no `UBodySetup`, `blockout` = the
	// leftover editor volume, `tiny` = below the decorative cut.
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
				+ std::to_string(SkippedBlockout) + " editor blockout volume(s)" });
	}
}

/// @brief Tier 0 test: UE's own collision authoring says this mesh carries SIMPLE collision.
///
/// This replaces the 29-substring name table AND the ">= 2 m span" guess that used to define Tier 0. The
/// question the bake is really asking is "did the author expect the player to walk on / bump into this as
/// architecture?", and UE answers it in data: an `UBodySetup` whose `AggGeom` holds boxes / convexes is a
/// mesh whose AUTHOR drew simple collision, and `GetCollisionTraceFlag()` decides whether those simple
/// shapes are what queries use (`BodySetupEnums.h:10-21`; `CTF_UseComplexAsSimple` explicitly says the
/// simple shapes are IGNORED, which makes such a mesh a prop by the author's own statement).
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