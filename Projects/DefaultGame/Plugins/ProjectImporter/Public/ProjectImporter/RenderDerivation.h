/// Native project protocol adapter. Builders consume only mesh sections and raw images.
/// No device, world or render service required. Scene publication is a separate operation.
#pragma once

#include <ProjectImporter/DerivedRenderResource.h>
#include <ProjectImporter/RenderSceneIndexTexture.h>
#include <GeometryBuilder/GeometryBuilder.h>
#include <GeometryBuilder/GeometryHierarchy.h>
#include <GeometryBuilder/GeometryPages.h>
#include <TextureBuilder/TextureBuilder.h>

#include <functional>

namespace Maho
{

/// A texture ID alone cannot distinguish different uses of the same source image.
/// ResourceIndex addresses the immutable product in this batch. Bindings keep project IDs.
struct FDerivedTextureBinding
{
	std::string MaterialId;
	std::string RoleType;
	std::string TextureId;
	std::size_t ResourceIndex = 0;
};

/// One entry per unique geometry. Resources[LeafResourceIndex].AssetIds lists all mesh aliases.
/// Only PageResourceIndex is required for deployment. Leaves and hierarchy are build inputs.
struct FDerivedGeometryBinding
{
	std::size_t LeafResourceIndex = 0;
	std::size_t HierarchyResourceIndex = 0;
	std::size_t PageResourceIndex = 0;
};

struct FRenderAssetProducts
{
	std::vector<FDerivedRenderResource> Resources;
	std::vector<FDerivedTextureBinding> TextureBindings;
	std::vector<FDerivedGeometryBinding> GeometryBindings;
};

/// Optional offline observers see the winning cache file. A veto cancels publication of the
/// result batch. Do not retain references. Each unique image mip is visited in increasing order.
struct FRenderDerivationInspection
{
	std::function<bool(std::size_t, const GeometryBuilder::FDirectory&, const GeometryBuilder::FStatistics&)> Geometry;
	std::function<bool(std::size_t, const TextureBuilder::FDirectory&, const FVirtualResourceReader&,
		std::uint32_t, std::span<const std::byte>)> Mip;
	std::function<bool(const FDerivedGeometryBinding&, const GeometryBuilder::Hierarchy::FHierarchy&)> Hierarchy;
	std::function<bool(const FDerivedGeometryBinding&, const GeometryBuilder::Hierarchy::FHierarchy&,
		const GeometryBuilder::Pages::FDirectory&)> Pages;
};

namespace DerivedRenderDetail
{
struct FVerifiedLeaves
{
	std::size_t Index;
	FVirtualResourceReader Reader;
};

inline bool DeriveMesh(const FRenderAssetMesh& Mesh, FResourceBatch& Batch, std::vector<FVerifiedLeaves>& Leaves,
	const FRenderDerivationInspection& Inspection, std::string& Error)
{
	std::vector<GeometryBuilder::FSourceSection> Sections;
	Sections.reserve(Mesh.Sections.size());
	for (const auto& S : Mesh.Sections)
		Sections.push_back({ &S.Geometry, S.NodeIndex, S.PrimitiveIndex, S.MaterialSlotIndex, S.SourceFlags() });
	const GeometryBuilder::FInput Input{ Sections };
	FVirtualResourceId Id;
	if (!GeometryBuilder::Identity(Input, Id))
	{
		Error = "invalid geometry input: " + Mesh.Desc.MeshId;
		return false;
	}
	const auto Verify = [&](const FVirtualResourceReader& Reader, std::size_t Index)
	{
		GeometryBuilder::FStatistics Stats;
		if (!GeometryBuilder::Verify(Input, Reader, &Stats)) return false;
		if (Inspection.Geometry)
		{
			GeometryBuilder::FDirectory Dir;
			if (!GeometryBuilder::DecodeDirectory(*Reader.GetDirectory(), Dir) || !Inspection.Geometry(Index, Dir, Stats))
				return false;
		}
		// Retain the authenticated directory and range source, never a second mesh image.
		Leaves.push_back({ Index, Reader });
		return true;
	};
	std::size_t ResourceIndex{};
	return Batch.Resolve(Mesh.Desc.MeshId, false, Id,
		[&](auto& Bytes) { return GeometryBuilder::Build(Input, Bytes); }, Verify, ResourceIndex, Error);
}

inline bool DeriveGeometryProducts(const FVerifiedLeaves& Leaves, FResourceBatch& Batch,
	FDerivedGeometryBinding& Binding, const FRenderDerivationInspection& Inspection, std::string& Error)
{
	namespace Dag = GeometryBuilder::Hierarchy;
	namespace Pages = GeometryBuilder::Pages;
	FVirtualResourceId DagId, PageId;
	// Appending the hierarchy can relocate Batch.Resources. Take the aliases by value.
	const auto Aliases = Batch.Resources[Leaves.Index].AssetIds;
	if (!Dag::Identity(Leaves.Reader.GetDirectory()->Identity, DagId) || !Pages::Identity(DagId, PageId))
	{
		Error = "invalid hierarchy input: " + Aliases.front();
		return false;
	}
	Binding.LeafResourceIndex = Leaves.Index;
	// Keep just this mesh's verified graph alive through packing and readback.
	// The next alias shares both products without re-opening the hierarchy.
	Dag::FHierarchy Hierarchy;
	const auto VerifyDag = [&](const FVirtualResourceReader& Reader, std::size_t)
	{
		return Dag::Verify(Leaves.Reader, Reader, Hierarchy);
	};
	for (const auto& Alias : Aliases)
		if (!Batch.Resolve(Alias, false, DagId, [&](auto& Bytes) { return Dag::Build(Leaves.Reader, Bytes); },
			VerifyDag, Binding.HierarchyResourceIndex, Error)) return false;

	Pages::FDirectory Directory;
	const auto VerifyPages = [&](const FVirtualResourceReader& Reader, std::size_t)
	{
		return Pages::Verify(Hierarchy, Reader, Directory) && Directory.DagId == DagId;
	};
	for (const auto& Alias : Aliases)
		if (!Batch.Resolve(Alias, false, PageId, [&](auto& Bytes) { return Pages::Build(Hierarchy, DagId, Bytes); },
			VerifyPages, Binding.PageResourceIndex, Error)) return false;

	if ((Inspection.Hierarchy && !Inspection.Hierarchy(Binding, Hierarchy))
		|| (Inspection.Pages && !Inspection.Pages(Binding, Hierarchy, Directory)))
	{
		Error = "derived geometry inspection failed: " + Aliases.front();
		return false;
	}
	return true;
}

inline bool DeriveTexture(const FRenderAssetTexture& Texture, ESemantic Semantic, float Threshold,
	FResourceBatch& Batch, std::size_t& ResourceIndex, const FRenderDerivationInspection& Inspection, std::string& Error)
{
	const auto& Image = Texture.Image;
	auto Input = TextureSettings(Image.Width, Image.Height);
	Input.Layers.push_back({ Semantic, Threshold, Image.Rgba8 });
	FVirtualResourceId Id;
	if (!TextureBuilder::Identity(Input, Id))
	{
		Error = "invalid texture input: " + Texture.Desc.TextureId;
		return false;
	}
	const auto Verify = [&](const FVirtualResourceReader& Reader, std::size_t Index)
	{
		TextureBuilder::FDirectory Dir;
		if (!TextureBuilder::DecodeDirectory(*Reader.GetDirectory(), Dir) || Dir.Layers.size() != 1) return false;
		std::vector<std::byte> Bytes;
		for (std::uint32_t Level = 0; Level < Dir.Mips.size(); ++Level)
		{
			if (!TextureBuilder::ReadMip(Dir, Reader, 0, Level, Bytes) || (Level == 0 && Bytes != Image.Rgba8))
				return false;
			if (Inspection.Mip && !Inspection.Mip(Index, Dir, Reader, Level, Bytes)) return false;
		}
		return true;
	};
	return Batch.Resolve(Texture.Desc.TextureId, true, Id,
		[&](auto& Bytes) { return TextureBuilder::Build(Input, Bytes); }, Verify, ResourceIndex, Error);
}
} // namespace DerivedRenderDetail

/// Inputs are the validated A0 selection. The immutable per-resource cache may contain new
/// objects after an interrupted batch. No references escape in Out unless all products verify.
[[nodiscard]] inline bool BuildRenderAssets(const FRenderAssetInputs& Inputs,
	const std::filesystem::path& CacheRoot, FRenderAssetProducts& Out, std::string& Error,
	const FRenderDerivationInspection& Inspection = {})
{
	using namespace DerivedRenderDetail;
	Out = {};
	Error.clear();
	if (CacheRoot.empty() || Inputs.Meshes.empty())
	{
		Error = "empty cache root or mesh selection";
		return false;
	}
	FResourceBatch Batch(CacheRoot);
	std::vector<FVerifiedLeaves> Leaves;
	for (const auto& Mesh : Inputs.Meshes)
		if (!DeriveMesh(Mesh, Batch, Leaves, Inspection, Error)) return false;

	std::map<std::string_view, const FRenderAssetTexture*> Sources;
	for (const auto& Texture : Inputs.Textures)
	{
		if (!Sources.emplace(Texture.Desc.TextureId, &Texture).second)
		{
			Error = "duplicate texture: " + Texture.Desc.TextureId;
			return false;
		}
	}
	// Avoid re-hashing image bytes on every material edge. The producer key independently
	// deduplicates aliases with identical bytes, extents and build settings across IDs.
	std::map<std::tuple<std::string_view, ESemantic, float>, std::size_t> Variants;
	std::vector<FDerivedTextureBinding> Bindings;
	for (const auto& Material : Inputs.Materials)
	{
		ForEachMaterialTextureId(Material, [&](std::string_view Field, const std::string& TextureId)
		{
			if (!Error.empty()) return;
			const auto It = Sources.find(TextureId);
			ESemantic Semantic{};
			float Threshold{};
			if (It == Sources.end() || !TextureUsage(Material, Field, *It->second, Semantic, Threshold))
			{
				Error = "invalid texture binding: " + Material.MaterialId + "." + std::string(Field) + " -> " + TextureId;
				return;
			}
			const auto [Entry, Inserted] = Variants.try_emplace({ It->first, Semantic, Threshold }, 0);
			if (Inserted && !DeriveTexture(*It->second, Semantic, Threshold, Batch, Entry->second, Inspection, Error))
				return;
			Bindings.push_back({ Material.MaterialId, std::string(Field), TextureId, Entry->second });
		});
		if (!Error.empty()) return false;
	}
	std::vector<FDerivedGeometryBinding> GeometryBindings;
	for (const auto& Source : Leaves)
		if (!DeriveGeometryProducts(Source, Batch, GeometryBindings.emplace_back(), Inspection, Error)) return false;
	Out.Resources = std::move(Batch.Resources);
	Out.GeometryBindings = std::move(GeometryBindings);
	Out.TextureBindings = std::move(Bindings);
	return true;
}

} // namespace Maho
