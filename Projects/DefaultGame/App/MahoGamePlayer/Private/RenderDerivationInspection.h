/// @file Offline product report. Readback uses persisted pages and includes no runtime residency claims.
#pragma once

#include "InspectionHost.h"
#include <ProjectImporter/RenderDerivation.h>
#include <GeometryBuilder/GeometryCut.h>
#include <GeometryBuilder/GeometryPageInstall.h>

#include <format>
#include <map>

namespace Maho::Inspection
{
namespace RenderInputDetail
{

[[nodiscard]] inline std::string_view AddressName(TextureBuilder::EAddressType Type)
{
	using T = TextureBuilder::EAddressType;
	switch (Type)
	{
	case T::Repeat: return "Repeat";
	case T::Clamp: return "Clamp";
	case T::Mirror: return "Mirror";
	default: return {};
	}
}

[[nodiscard]] inline std::string_view SemanticName(TextureBuilder::ESemanticType Type)
{
	using T = TextureBuilder::ESemanticType;
	switch (Type)
	{
	case T::ColorSrgb: return "ColorSrgb";
	case T::ColorLinear: return "ColorLinear";
	case T::Normal: return "Normal";
	case T::Data: return "Data";
	default: return {};
	}
}

[[nodiscard]] inline std::string IndexArray(std::span<const std::uint32_t> Ids)
{
	std::string Json = "[";
	for (auto Id : Ids)
	{
		if (Json.size() != 1) Json += ',';
		Json += std::to_string(Id);
	}
	return Json + "]";
}

[[nodiscard]] inline std::string ReductionStats(const GeometryBuilder::Hierarchy::FRejectionStats& S)
{
	return std::format(
		R"({{"collapses":{},"locked":{},"topology":{},"material":{},"attribute":{},"fold":{},"numerical":{}}})",
		S.Collapses, S.Locked, S.Topology, S.Material, S.Attribute, S.Fold, S.Numerical);
}

/// Replay the verified graph, including exact reductions with zero error, in
/// both directions. No projected error policy or runtime residency is implied.
[[nodiscard]] inline bool ReplayCut(const GeometryBuilder::Hierarchy::FHierarchy& H)
{
	GeometryBuilder::Hierarchy::FCut Cut(H);
	const auto All = [](auto) { return true; };
	for (std::size_t I = H.Groups.size(); I > 0; --I)
		if (!Cut.TryRefine(I - 1, All)) return false;
	const auto Active = Cut.ActiveMask();
	for (std::size_t I = 0; I < Active.size(); ++I)
		if ((Active[I] != 0) != (I < H.Leaves.ClusterCount)) return false;
	for (std::size_t I = 0; I < H.Groups.size(); ++I)
		if (!Cut.TryCoarsen(I, All)) return false;
	for (std::size_t I = 0; I < Active.size(); ++I)
		if ((Active[I] != 0) != (H.Nodes[I].ConsumingGroup == UINT32_MAX)) return false;
	return true;
}

[[nodiscard]] inline std::string HierarchyJson(const FDerivedGeometryBinding& Binding,
	const GeometryBuilder::Hierarchy::FHierarchy& H)
{
	// Creation passes count freshly generated clusters only. Stalled clusters
	// remain in their own pass even if they are consumed several passes later.
	struct FPass
	{
		std::uint64_t Clusters{}, Triangles{}, Vertices{}, Roots{}, Groups{}, ExternalEdges{};
		std::uint64_t RemovedClusters{}, RemovedTriangles{}, RemovedVertices{};
		double MaxError{}, MaxLodRadius{}, MaxRadius{}, SurfaceArea{};
	};
	std::map<std::uint32_t, FPass> Passes;
	std::uint64_t RootTriangles = 0;
	for (std::size_t I = 0; I < H.Nodes.size(); ++I)
	{
		const auto& N = H.Nodes[I];
		const auto& C = H.Clusters[I];
		auto& P = Passes[N.Level];
		++P.Clusters;
		P.Triangles += C.Triangles.size();
		P.Vertices += C.Vertices.size();
		P.SurfaceArea += C.Bounds.SurfaceArea;
		P.MaxError = (std::max)(P.MaxError, N.Error);
		P.MaxLodRadius = (std::max)(P.MaxLodRadius, N.LodRadius);
		P.MaxRadius = (std::max)(P.MaxRadius, C.Bounds.Radius);
		if (N.ConsumingGroup == UINT32_MAX)
		{
			++P.Roots;
			RootTriangles += C.Triangles.size();
		}
		for (const auto& T : C.Triangles)
			for (const auto& E : T.Edges)
				if (E.ExternalCount) ++P.ExternalEdges;
	}
	std::string Json = std::format(
		R"({{"resourceIndex":{},"leafResourceIndex":{},"clusters":{},"groups":{},"roots":{},"rootTriangles":{},)"
		R"("stalledGroups":{},"stalledStats":{},"cutReplayed":true,"reductions":[)",
		Binding.HierarchyResourceIndex, Binding.LeafResourceIndex, H.Nodes.size(), H.Groups.size(),
		IndexArray(H.Roots), RootTriangles, H.StalledGroups, ReductionStats(H.StalledStats));
	for (std::size_t I = 0; I < H.Groups.size(); ++I)
	{
		const auto& G = H.Groups[I];
		const auto& N = H.Nodes[G.Parents.front()];
		auto& P = Passes[N.Level];
		++P.Groups;
		P.RemovedClusters += G.Children.size();
		for (auto Id : G.Children)
		{
			P.RemovedTriangles += H.Clusters[Id].Triangles.size();
			P.RemovedVertices += H.Clusters[Id].Vertices.size();
		}
		if (I != 0) Json += ',';
		Json += std::format(
			R"({{"group":{},"level":{},"children":{},"parents":{},"witnesses":{},"targetTriangles":{},)"
			R"("lockedPositions":{},"localError":{},"error":{},"lodSphere":[{},{},{},{}],"stats":{}}})",
			I, N.Level, IndexArray(G.Children), IndexArray(G.Parents), G.Witnesses.size(), G.TargetTriangles,
			G.LockedPositions, G.LocalError, N.Error, N.LodCenter.X, N.LodCenter.Y, N.LodCenter.Z, N.LodRadius,
			ReductionStats(G.Stats));
	}
	Json += R"(],"levels":[)";
	std::uint64_t ActiveClusters{}, ActiveTriangles{}, ActiveVertices{};
	for (const auto& [Level, P] : Passes)
	{
		ActiveClusters = ActiveClusters - P.RemovedClusters + P.Clusters;
		ActiveTriangles = ActiveTriangles - P.RemovedTriangles + P.Triangles;
		ActiveVertices = ActiveVertices - P.RemovedVertices + P.Vertices;
		if (Level != Passes.begin()->first) Json += ',';
		Json += std::format(
			R"({{"level":{},"clusters":{},"triangles":{},"localVertices":{},"roots":{},"groups":{},)"
			R"("activeClusters":{},"activeTriangles":{},"activeLocalVertices":{},)"
			R"("maxError":{},"maxLodRadius":{},"maxRadius":{},"surfaceArea":{},"externalEdges":{}}})",
			Level, P.Clusters, P.Triangles, P.Vertices, P.Roots, P.Groups, ActiveClusters, ActiveTriangles, ActiveVertices,
			P.MaxError, P.MaxLodRadius, P.MaxRadius, P.SurfaceArea, P.ExternalEdges);
	}
	return Json + "]}";
}

/// Compare the deployment-only oracle against the offline graph. Keep one
/// snapshot at a time, including when replaying each group's minimum request.
[[nodiscard]] inline bool InstallReference(const GeometryBuilder::Hierarchy::FHierarchy& H,
	const GeometryBuilder::Pages::FDirectory& D, std::string& Json)
{
	namespace P = GeometryBuilder::Pages;
	const auto Count = static_cast<std::uint32_t>(D.Pages.size());
	constexpr P::FInstallResource Owner{ 0, 1 };
	std::vector<P::FInstallMapping> Map(Count);
	std::vector<P::FInstallSlot> Slots(Count);
	for (std::uint32_t I = 0; I < Count; ++I) Slots[Count - I - 1] = { Owner, I, 1 };
	const auto Include = [&](std::uint32_t I) { Map[I] = { Count - I - 1, 1 }; };
	P::FInstallSnapshot State;
	const auto CheckCut = [&]
	{
		if (!P::EvaluateInstall(D, Owner, Map, Slots, State)) return false;
		// Both a prefix and the requested page set must be parent-closed.
		// The reference DAG therefore needs only the explicit membership.
		for (std::size_t I = 0; I < Map.size(); ++I)
			if ((State.PageReady[I] != 0) != (Map[I].Slot != P::KNone)) return false;
		GeometryBuilder::Hierarchy::FCut Cut(H);
		for (auto I = H.Groups.size(); I > 0; --I)
			(void)Cut.TryRefine(I - 1, [&](auto Id) { return Map[D.Clusters[Id].Page].Slot != P::KNone; });
		return std::ranges::equal(State.Expanded, Cut.ExpandedMask())
			&& std::ranges::equal(State.Active, Cut.ActiveMask());
	};
	std::uint32_t Previous = 0;
	for (auto Prefix : { D.RootPageCount, D.RootPageCount + (Count - D.RootPageCount) / 2, Count })
	{
		if (Prefix == Previous) continue;
		for (auto I = Previous; I < Prefix; ++I) Include(I);
		if (!CheckCut()) return false;
		std::uint64_t Triangles = 0;
		for (std::size_t I = 0; I < State.Active.size(); ++I)
			if (State.Active[I]) Triangles += D.Clusters[I].TriangleCount;
		if (Previous) Json += ',';
		Json += std::format(R"({{"prefixPages":{},"expandedGroups":{},"activeClusters":{},"activeTriangles":{}}})",
			Prefix, std::ranges::count(State.Expanded, 1), std::ranges::count(State.Active, 1), Triangles);
		Previous = Prefix;
	}
	Json += R"(],"requestPageCounts":[)";
	std::vector<std::uint32_t> Request;
	for (std::uint32_t Group = 0; Group < D.Groups.size(); ++Group)
	{
		if (!P::RequestPages(D, std::span(&Group, 1), Request)) return false;
		std::ranges::fill(Map, P::FInstallMapping{});
		for (auto Page : Request)
		{
			if (Page >= Count || Map[Page].Slot != P::KNone) return false;
			Include(Page);
		}
		if (!CheckCut() || !State.Expanded[Group]) return false;
		if (Group) Json += ',';
		Json += std::to_string(Request.size());
	}
	return true;
}

[[nodiscard]] inline bool PageJson(const FDerivedGeometryBinding& Binding,
	const GeometryBuilder::Hierarchy::FHierarchy& H, const GeometryBuilder::Pages::FDirectory& D, std::string& Json)
{
	namespace P = GeometryBuilder::Pages;
	if (!Json.empty()) Json += ',';
	Json += std::format(
		R"({{"resourceIndex":{},"leafResourceIndex":{},"hierarchyResourceIndex":{},"clusters":{},"groups":{},)"
		R"("rootClusters":{},"rootPages":{},"streamPages":{},"parts":{},"traversalNodes":{},)"
		R"("pageBytes":{},"maxClustersPerPage":{},"installReference":[)",
		Binding.PageResourceIndex, Binding.LeafResourceIndex, Binding.HierarchyResourceIndex,
		D.Clusters.size(), D.Groups.size(), D.RootClusterCount, D.RootPageCount, D.Pages.size() - D.RootPageCount,
		D.Parts.size(), D.Nodes.size(), P::KPageBytes, P::KMaxClusters);
	if (!InstallReference(H, D, Json)) return false;
	Json += R"(],"pages":[)";
	for (std::size_t I = 0; I < D.Pages.size(); ++I)
	{
		const auto& Page = D.Pages[I];
		if (I) Json += ',';
		Json += std::format(
			R"({{"index":{},"pinned":{},"gpuBytes":{},"clusterCount":{},"clusters":{},"dependencies":{},"parts":[)",
			I, I < D.RootPageCount, Page.GpuBytes, Page.Clusters.size(),
			IndexArray(Page.Clusters), IndexArray(Page.Dependencies));
		for (auto PartIndex : Page.Parts)
		{
			const auto& Part = D.Parts[PartIndex];
			if (PartIndex != Page.Parts.front()) Json += ',';
			Json += std::format(R"({{"group":{},"firstCluster":{},"clusterCount":{},"treeSlot":{}}})",
				Part.Group == P::KNone ? "null" : std::to_string(Part.Group),
				Part.FirstCluster, Part.ClusterCount, Part.TreeSlot);
		}
		Json += "]}";
	}
	Json += "]}";
	return true;
}

struct FDerivationReport
{
	std::string Geometry;
	std::string Hierarchies;
	std::string Pages;
	std::string Textures;

	[[nodiscard]] FRenderDerivationInspection Observer()
	{
		FRenderDerivationInspection Out;
		Out.Geometry = [this](std::size_t Index, const GeometryBuilder::FDirectory& Dir,
			const GeometryBuilder::FStatistics& S)
		{
			// Incidence counts refer to undirected edges. External edges count directed
			// triangle sides touching a cluster other than their own.
			if (!Geometry.empty()) Geometry += ',';
			Geometry += std::format(
				R"({{"resourceIndex":{},"sections":{},"vertices":{},"positions":{},"triangles":{},"clusters":{},)"
				R"("maxTriangles":{},"maxVertices":{},"maxMaterials":{},"localVertices":{},)"
				R"("degenerateTriangles":{},"isolatedTriangles":{},"boundaryEdges":{},"nonManifoldEdges":{},)"
				R"("orientationConflicts":{},"externalEdges":{},"oppositePairs":{}}})",
				Index, Dir.Sections.size(), Dir.VertexCount, Dir.PositionCount, Dir.TriangleCount, Dir.ClusterCount,
				S.MaxTriangles, S.MaxVertices, S.MaxMaterials, S.LocalVertices,
				S.DegenerateTriangles, S.IsolatedTriangles, S.BoundaryEdges, S.NonManifoldEdges,
				S.OrientationConflicts, S.ExternalEdges, S.OppositePairs);
			return true;
		};
		Out.Hierarchy = [this](const FDerivedGeometryBinding& Binding, const GeometryBuilder::Hierarchy::FHierarchy& H)
		{
			if (!ReplayCut(H)) return false;
			if (!Hierarchies.empty()) Hierarchies += ',';
			Hierarchies += HierarchyJson(Binding, H);
			return true;
		};
		Out.Pages = [this](const auto& Binding, const auto& H, const auto& Directory)
		{
			return PageJson(Binding, H, Directory, Pages);
		};
		Out.Mip = [this](std::size_t Index, const TextureBuilder::FDirectory& Dir, const FVirtualResourceReader& Reader,
			std::uint32_t Level, std::span<const std::byte> Bytes)
		{
			const auto& Layer = Dir.Layers.front();
			if (Level == 0)
			{
				if (!Textures.empty()) Textures += ',';
				Textures += std::format(
					R"({{"resourceIndex":{},"storageType":"{}","semanticType":"{}","tileSize":{},"borderSize":{},)"
					R"("addressU":"{}","addressV":"{}","sampleFilterType":"Bilinear",)"
					R"("alphaThreshold":{},"firstResidentMip":{},"mips":[)",
					Index, Dir.StorageType == TextureBuilder::EStorageType::Virtual ? "Virtual" : "Resident",
					SemanticName(Layer.SemanticType), Dir.TileSize, Dir.BorderSize, AddressName(Dir.AddressU),
					AddressName(Dir.AddressV), Layer.AlphaThreshold, Dir.FirstResidentMip);
			}
			else Textures += ',';

			const auto& M = Dir.Mips[Level];
			// The first internal tile boundary on each split axis. A single tile has no seam.
			const double U = M.TilesX > 1 ? static_cast<double>(Dir.TileSize) / M.Width : 0.5;
			const double V = M.TilesY > 1 ? static_cast<double>(Dir.TileSize) / M.Height : 0.5;
			std::array<double, 4> Sample{};
			if (!TextureBuilder::SampleBilinear(Dir, Reader, 0, Level, U, V, Sample)) return false;
			std::string Coverage = "null";
			if (Layer.AlphaThreshold > 0)
			{
				std::uint64_t Covered = 0;
				for (std::size_t I = 3; I < Bytes.size(); I += 4)
					if (static_cast<float>(std::to_integer<unsigned>(Bytes[I])) / 255.f >= Layer.AlphaThreshold)
						++Covered;
				Coverage = std::to_string(Covered);
			}
			// ReadMip already validated the reconstructed base level against this hash.
			const auto Hash = Level == 0 ? Layer.SourceHash : ComputeSha256(Bytes);
			Textures += std::format(
				R"({{"width":{},"height":{},"tilesX":{},"tilesY":{},"sha256":"{}","coveredTexels":{},)"
				R"("sampleUV":[{},{}],"sample":[{},{},{},{}]}})",
				M.Width, M.Height, M.TilesX, M.TilesY, Hash.ToHexString(), Coverage,
				U, V, Sample[0], Sample[1], Sample[2], Sample[3]);
			if (Level + 1 == Dir.Mips.size()) Textures += "]}";
			return true;
		};
		return Out;
	}

	[[nodiscard]] std::string Fields(const std::vector<FDerivedTextureBinding>& Bindings) const
	{
		std::string Json = R"(,"geometryProducts":[)" + Geometry + R"(],"textureProducts":[)" + Textures
			+ R"(],"hierarchyProducts":[)" + Hierarchies + R"(],"pageProducts":[)" + Pages + R"(],"textureBindings":[)";
		bool First = true;
		for (const auto& Binding : Bindings)
		{
			if (!First) Json += ',';
			First = false;
			Json += std::format(R"({{"materialId":{},"roleType":{},"textureId":{},"resourceIndex":{}}})",
				JsonQuoted(Binding.MaterialId), JsonQuoted(Binding.RoleType), JsonQuoted(Binding.TextureId), Binding.ResourceIndex);
		}
		return Json + "]";
	}
};

} // namespace RenderInputDetail
} // namespace Maho::Inspection
