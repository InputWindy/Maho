/// Shared result and immutable publication for source snapshots and render products.
#pragma once

#include <VirtualResource/VirtualResourceCache.h>

#include <map>
#include <tuple>
#include <type_traits>

namespace Maho
{

struct FDerivedRenderResource
{
	std::vector<std::string> AssetIds;
	bool bTexture = false;
	std::string RelativePath;
	bool bCacheHit = false;  ///< Verified before invoking the packer. CPU decoding has already run.
	bool bPublished = false; ///< Both false if a concurrent publisher supplied identical bytes.
	FVirtualResourceDirectory Directory;
};

namespace DerivedRenderDetail
{
/// Scoped to one project build. Inspect reads the actual winning file once per distinct key.
/// All aliases still appear in the result even if a different project ID supplied those bytes.
class FResourceBatch
{
public:
	explicit FResourceBatch(const std::filesystem::path& InRoot) : Root(InRoot), Cache(Root) {}

	std::vector<FDerivedRenderResource> Resources;

	template<class TPack, class TInspect>
	bool Resolve(const std::string& AssetId, bool bTexture, const FVirtualResourceId& Identity,
		TPack Pack, TInspect Inspect, std::size_t& Index, std::string& Error)
	{
		const auto Fail = [&](const char* Message)
		{
			Error = Message + AssetId;
			return false;
		};
		const auto Key = std::make_tuple(Identity.ProducerType, Identity.ProducerVersion, Identity.BuildKey);
		if (const auto It = ByKey.find(Key); It != ByKey.end())
		{
			Index = It->second;
			auto& Existing = Resources[Index];
			if (Existing.bTexture != bTexture) return Fail("derived key conflict: ");
			if (std::find(Existing.AssetIds.begin(), Existing.AssetIds.end(), AssetId) == Existing.AssetIds.end())
				Existing.AssetIds.push_back(AssetId);
			return true;
		}
		FDerivedRenderResource Resource;
		Resource.AssetIds.push_back(AssetId);
		Resource.bTexture = bTexture;
		Resource.RelativePath = Cache.GetPath(Identity).lexically_relative(Root).generic_string();
		FVirtualResourceReader Reader;
		Resource.bCacheHit = Cache.OpenVerified(Identity, Reader);
		if (!Resource.bCacheHit)
		{
			std::vector<std::byte> Image;
			if (!Pack(Image)) return Fail("derived packing failed: ");
			const auto Status = Cache.Publish(Identity, Image);
			if (Status == EVirtualResourcePublication::Conflict) return Fail("derived key conflict: ");
			Resource.bPublished = Status == EVirtualResourcePublication::Published;
			if ((!Resource.bPublished && Status != EVirtualResourcePublication::AlreadyPresent)
				|| !Cache.OpenVerified(Identity, Reader)) return Fail("derived publication failed: ");
		}
		Index = Resources.size();
		if constexpr (!std::is_same_v<TInspect, std::nullptr_t>)
			if (!Inspect(Reader, Index)) return Fail("derived decode or source comparison failed: ");
		Resource.Directory = *Reader.GetDirectory();
		Resources.push_back(std::move(Resource));
		ByKey.emplace(Key, Index);
		return true;
	}

private:
	std::filesystem::path Root;
	FVirtualResourceCache Cache;
	std::map<std::tuple<std::uint32_t, std::uint32_t, FContentHash256>, std::size_t> ByKey;
};
} // namespace DerivedRenderDetail
} // namespace Maho
