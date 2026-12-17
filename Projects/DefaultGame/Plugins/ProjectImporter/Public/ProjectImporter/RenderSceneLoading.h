/// Runtime entry point. No source resolver, build cache, world mutation or GPU allocation.
#pragma once

#include <ProjectImporter/RenderSceneIndex.h>
#include <VirtualResource/VirtualResource.h>

namespace Maho
{
[[nodiscard]] inline std::string RenderScenePath(const FContentHash256& Revision)
{
	return "scenes/" + Revision.ToHexString() + ".mrsi";
}

struct FLoadedRenderResource
{
	FVirtualResourceReader Reader;
	FRenderSceneDirectory Directory;
	/// Upload-ready bytes with MVRS page IDs. GPAG internal page indices are zero based.
	std::vector<FVirtualPageData> Pinned;
};

/// Owned revision, with Resources in Index.Resources order. Hold this snapshot until
/// all reads finish and release it before unloading the VFS backend module.
struct FLoadedRenderScene
{
	FContentHash256 Revision;
	std::uint64_t IndexBytes = 0;
	FRenderSceneIndex Index;
	std::vector<FLoadedRenderResource> Resources;
};

struct FRenderSceneOpenTrace
{
	FVirtualReadRange Index{};
	std::vector<FVirtualReadTrace> Resources;
};

/// The revision authenticates all references, independently of subsequent changes
/// to mount priority. The caller can retain its previous scene on any failure.
/// Only requested diagnostics allocate trace entries. They end when this call returns.
[[nodiscard]] inline bool OpenRenderScene(const IVirtualFileSystem& Vfs, std::string_view VirtualRoot,
	const FContentHash256& Revision, FLoadedRenderScene& Out, std::string& Error,
	FRenderSceneOpenTrace* Trace = nullptr, const FVirtualResourceLimits& Limits = {})
{
	Error.clear();
	const auto Fail = [&](const std::string& Reason)
	{
		Error = "scene " + Revision.ToHexString() + ": " + Reason;
		return false;
	};
	if (!Revision.IsValid() || VirtualRoot.empty() || !VirtualRoot.starts_with('/')
		|| (VirtualRoot.size() > 1 && VirtualRoot.ends_with('/'))) return Fail("invalid entry point");
	const std::string Prefix = VirtualRoot == "/" ? "/" : std::string(VirtualRoot) + "/";
	FLoadedRenderScene Candidate;
	Candidate.Revision = Revision;
	FRenderSceneOpenTrace Reads;
	{
		FVFSRangeSource Entry;
		if (!Vfs.OpenRangeSource(Prefix + RenderScenePath(Revision), Entry)) return Fail("missing index");
		Candidate.IndexBytes = Entry.GetSize();
		std::vector<std::byte> Image;
		if (Candidate.IndexBytes == 0 || Candidate.IndexBytes > KMaxRenderSceneIndexBytes
			|| !Entry.ReadExact(0, static_cast<std::size_t>(Candidate.IndexBytes), Image)
			|| ComputeSha256(Image) != Revision) return Fail("invalid index size or digest");
		Reads.Index = { 0, Image.size() };
		if (!DecodeRenderSceneIndex(Image, Candidate.Index, Error)) return Fail(Error);
	}

	const auto& Resources = Candidate.Index.Resources;
	Candidate.Resources.resize(Resources.size());
	if (Trace) Reads.Resources.resize(Resources.size());
	std::vector<const FVirtualResourceDirectory*> Directories;
	Directories.reserve(Resources.size());
	for (std::size_t I = 0; I < Resources.size(); ++I)
	{
		const auto& Resource = Resources[I];
		const auto Name = VirtualResourcePath(Resource.Identity);
		FVFSRangeSource Source;
		auto& Reader = Candidate.Resources[I].Reader;
		if (!Vfs.OpenRangeSource(Prefix + Name, Source)
			|| !Reader.Open(std::move(Source), Resource.Identity, Limits, Trace ? &Reads.Resources[I] : nullptr)
			|| Reader.GetDirectory()->DirectoryHash != Resource.DirectoryHash)
			return Fail("resource missing or wrong directory: " + Name);
		Directories.push_back(Reader.GetDirectory());
	}
	// Cross-check the typed directories before allocating even the first resident page.
	std::vector<FRenderSceneDirectory> Layouts;
	if (!ValidateRenderSceneResources(Candidate.Index, Directories, Layouts, Error)) return Fail(Error);
	for (std::size_t I = 0; I < Resources.size(); ++I)
	{
		auto& Asset = Candidate.Resources[I];
		Asset.Directory = std::move(Layouts[I]);
		const auto Pin = [&](std::uint64_t PageId)
		{
			auto& Page = Asset.Pinned.emplace_back();
			Page.Id = PageId;
			if (!Asset.Reader.ReadPage(PageId, Page.Bytes, Trace ? &Reads.Resources[I] : nullptr))
				return Fail("invalid resident page " + std::to_string(PageId) + ": "
					+ VirtualResourcePath(Resources[I].Identity));
			return true;
		};
		if (const auto* Geometry = std::get_if<GeometryBuilder::Pages::FDirectory>(&Asset.Directory))
		{
			for (std::uint32_t P = 0; P < Geometry->RootPageCount; ++P)
				if (!Pin(P + 1)) return false;
		}
		else
		{
			const auto& Texture = std::get<TextureBuilder::FDirectory>(Asset.Directory);
			// Every mip in the resident suffix has one tile, for every layer.
			// Read coarse first, including all levels of ordinary resident textures.
			for (auto Level = Texture.Mips.size(); Level > Texture.FirstResidentMip; --Level)
			{
				for (std::uint32_t Layer = 0; Layer < Texture.Layers.size(); ++Layer)
				{
					const auto* Page = Texture.FindPage(Layer, static_cast<std::uint32_t>(Level - 1), 0, 0);
					if (!Page) return Fail("resident texture layout: " + VirtualResourcePath(Resources[I].Identity));
					if (!Pin(Page->PageId)) return false;
				}
			}
		}
	}
	Out = std::move(Candidate);
	if (Trace) *Trace = std::move(Reads);
	return true;
}
} // namespace Maho
