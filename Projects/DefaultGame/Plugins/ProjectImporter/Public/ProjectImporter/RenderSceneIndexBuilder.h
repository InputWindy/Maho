/// Project-only adapter from the verified selection and build batch to an
/// immutable runtime graph. Input paths and build-only products stop here.
#pragma once

#include <ProjectImporter/RenderSceneIndex.h>
#include <ProjectImporter/RenderDerivation.h>

namespace Maho
{
[[nodiscard]] inline bool BuildRenderSceneIndex(const FRenderAssetInputs& Inputs,
	const FRenderAssetProducts& Products, FRenderSceneIndex& Out, std::string& Error)
{
	Error.clear();
	const auto Fail = [&](std::string Message){ Error = std::move(Message); return false; };
	FRenderSceneIndex S;
	S.WorldName = Inputs.WorldName;
	S.Environment = Inputs.Environment;
	S.Instances = Inputs.Instances;
	S.Materials = Inputs.Materials;
	for (const auto& M : S.Materials)
		if (!M.MmatPath.empty() || !M.MmatInstPath.empty())
			return Fail("external material requires a cooked representation: " + M.MaterialId);

	std::map<std::string_view, const FDerivedRenderResource*> Meshes;
	std::set<std::size_t> Required;
	for (const auto& B : Products.GeometryBindings)
	{
		if (B.PageResourceIndex >= Products.Resources.size() || !Required.insert(B.PageResourceIndex).second)
			return Fail("invalid geometry product binding");
		const auto& R = Products.Resources[B.PageResourceIndex];
		if (R.bTexture || R.AssetIds.empty()) return Fail("invalid GPAG asset table");
		for (const auto& Name : R.AssetIds)
			if (!Meshes.emplace(Name, &R).second) return Fail("duplicate GPAG asset " + Name);
	}
	if (Inputs.Meshes.size() != Meshes.size()) return Fail("incomplete GPAG asset table");
	for (const auto& Source : Inputs.Meshes)
	{
		const auto& Id = Source.Desc.MeshId;
		const auto It = Meshes.find(Id);
		if (It == Meshes.end()) return Fail("no GPAG product for " + Id);
		auto& M = S.Meshes.emplace_back();
		M.Desc = Source.Desc;
		M.Desc.GlbPath.clear();
		M.Resource = It->second->Directory.Identity;
		std::ranges::sort(M.Desc.VertexSlotBindings, {}, &FProjectVertexSlotBinding::SlotIndex);

		// Recompute the expected revision from this particular snapshot. Identical
		// slot layouts do not suffice to catch a batch from a different source edit.
		std::vector<GeometryBuilder::FSourceSection> Sections;
		for (const auto& Part : Source.Sections)
			Sections.push_back({ &Part.Geometry, Part.NodeIndex, Part.PrimitiveIndex, Part.MaterialSlotIndex, Part.SourceFlags() });
		GeometryBuilder::FDirectory Layout;
		FVirtualResourceId Leaves, Hierarchy, Pages;
		if (!GeometryBuilder::Detail::Describe({ Sections }, Layout, Leaves)
			|| !GeometryBuilder::Hierarchy::Identity(Leaves, Hierarchy)
			|| !GeometryBuilder::Pages::Identity(Hierarchy, Pages) || Pages != M.Resource)
			return Fail("GPAG revision mismatch for " + Id);
		M.Sections = std::move(Layout.Sections);
	}
	for (const auto& Source : Inputs.Textures)
	{
		if (!Source.Image.IsValid()) return Fail("invalid source texture " + Source.Desc.TextureId);
		auto& T = S.Textures.emplace_back();
		T.Desc = Source.Desc;
		T.Desc.PngPath.clear();
		T.bSrgbAuthored = Source.bSrgbAuthored;
		T.Width = Source.Image.Width;
		T.Height = Source.Image.Height;
		T.SourceHash = ComputeSha256(Source.Image.Rgba8);
	}
	for (const auto& B : Products.TextureBindings)
	{
		if (B.ResourceIndex >= Products.Resources.size()) return Fail("invalid texture product for " + B.TextureId);
		const auto& R = Products.Resources[B.ResourceIndex];
		if (!R.bTexture || std::ranges::find(R.AssetIds, B.TextureId) == R.AssetIds.end())
			return Fail("wrong texture product for " + B.TextureId);
		Required.insert(B.ResourceIndex);
		S.TextureBindings.push_back({ B.MaterialId, B.RoleType, B.TextureId, R.Directory.Identity });
	}
	std::vector<const FVirtualResourceDirectory*> Directories;
	for (const auto I : Required) Directories.push_back(&Products.Resources[I].Directory);
	std::sort(Directories.begin(), Directories.end(), [](const auto* A, const auto* B)
	{
		return RenderSceneDetail::Key(A->Identity) < RenderSceneDetail::Key(B->Identity);
	});
	for (const auto* D : Directories) S.Resources.push_back({ D->Identity, D->DirectoryHash });
	std::ranges::sort(S.Instances, {}, [](const auto& I) -> std::string_view { return I.Desc.InstanceId; });
	std::ranges::sort(S.Meshes, {}, [](const auto& M) -> std::string_view { return M.Desc.MeshId; });
	std::ranges::sort(S.Materials, {}, &FProjectMaterialDesc::MaterialId);
	std::ranges::sort(S.Textures, {}, [](const auto& T) -> std::string_view { return T.Desc.TextureId; });
	std::ranges::sort(S.TextureBindings, {}, RenderSceneDetail::Role);

	std::vector<FRenderSceneDirectory> Typed;
	if (!ValidateRenderSceneResources(S, Directories, Typed, Error)) return false;
	Out = std::move(S);
	return true;
}
} // namespace Maho
