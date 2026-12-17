/// Offline publication. The only visibility point is the immutable index.
#pragma once

#include <ProjectImporter/RenderSceneLoading.h>
#include <VirtualResource/VirtualResourceCache.h>

namespace Maho
{
struct FRenderScenePublication
{
	FContentHash256 Revision;
	std::uint64_t IndexBytes = 0;
	std::size_t ResourceCount = 0;
	std::size_t PublishedResources = 0;
	bool bPublishedIndex = false;
};

/// A failed operation may leave complete, reusable resources. There is no mutable
/// "current" pointer and no need to infer a revision from directory enumeration.
[[nodiscard]] inline bool PublishRenderScene(const FRenderSceneIndex& Index,
	const FVirtualResourceCache& Source, const std::filesystem::path& Root,
	FRenderScenePublication& Out, std::string& Error)
{
	using EResult = EVirtualResourcePublication;
	Error.clear();
	FRenderScenePublication Result;
	std::vector<std::byte> Image;
	FRenderSceneIndex Stored;
	if (!EncodeRenderSceneIndex(Index, Image, Error) || !DecodeRenderSceneIndex(Image, Stored, Error))
		return false;
	Result.Revision = ComputeSha256(Image);
	Result.IndexBytes = Image.size();
	Result.ResourceCount = Stored.Resources.size();

	// Copy independently of the source tree. Verify the staging file before publication,
	// and read the actual winning files back from the deployment root before committing.
	FVirtualResourceCache Destination(Root);
	std::vector<FVirtualResourceReader> Readers(Stored.Resources.size());
	std::vector<const FVirtualResourceDirectory*> Directories;
	Directories.reserve(Readers.size());
	for (std::size_t I = 0; I < Readers.size(); ++I)
	{
		const auto& Resource = Stored.Resources[I];
		const auto Status = Destination.PublishFrom(Source, Resource.Identity, Resource.DirectoryHash);
		if ((Status != EResult::Published && Status != EResult::AlreadyPresent)
			|| !Destination.OpenVerified(Resource.Identity, Readers[I])
			|| Readers[I].GetDirectory()->DirectoryHash != Resource.DirectoryHash)
		{
			Error = "scene " + Result.Revision.ToHexString() + (Status == EResult::Conflict
				? ": resource conflict: " : ": resource publication failed: ") + VirtualResourcePath(Resource.Identity);
			return false;
		}
		if (Status == EResult::Published) ++Result.PublishedResources;
		Directories.push_back(Readers[I].GetDirectory());
	}
	std::vector<FRenderSceneDirectory> Layouts;
	if (!ValidateRenderSceneResources(Stored, Directories, Layouts, Error)) return false;

	const auto Status = FImmutableResourceStore(Root).Publish(RenderScenePath(Result.Revision),
		[&](const auto& File) { return FImmutableResourceStore::WriteImage(File, Image); },
		[&](const auto& File, bool bWinner)
		{
			std::ifstream Stream(File, std::ios::binary | std::ios::ate);
			if (!Stream || Stream.tellg() != static_cast<std::streamoff>(Image.size())) return EResult::Conflict;
			std::vector<std::byte> Copy(Image.size());
			Stream.seekg(0);
			if (!Stream.read(reinterpret_cast<char*>(Copy.data()), static_cast<std::streamsize>(Copy.size()))
				|| Copy != Image) return EResult::Conflict;
			return bWinner ? EResult::AlreadyPresent : EResult::Published;
		});
	if (Status != EResult::AlreadyPresent && Status != EResult::Published)
	{
		Error = "scene index publication failed: " + Result.Revision.ToHexString();
		return false;
	}
	Result.bPublishedIndex = Status == EResult::Published;
	Out = Result;
	return true;
}
} // namespace Maho
