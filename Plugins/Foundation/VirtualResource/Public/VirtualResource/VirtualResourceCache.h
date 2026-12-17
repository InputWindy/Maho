/// @file Offline, immutable derived artifact cache. Runtime streaming opens the resource directly.
#pragma once

#include <VirtualResource/ImmutableResourceStore.h>
#include <VirtualResource/VirtualResource.h>

namespace Maho
{
/// The derived key addresses immutable content in a producer/version domain. Never replace a winner.
class FVirtualResourceCache
{
public:
	explicit FVirtualResourceCache(std::filesystem::path InRoot, FVirtualResourceLimits InLimits = {})
		: Root(std::move(InRoot)), Limits(InLimits) {}

	[[nodiscard]] std::filesystem::path GetPath(const FVirtualResourceId& Identity) const
	{
		if (Root.empty() || !Identity.IsValid()) return {};
		return Root / VirtualResourcePath(Identity);
	}

	/// A hit verifies every stored and decoded range. Only use off the frame path.
	[[nodiscard]] bool OpenVerified(FVirtualResourceId Identity, FVirtualResourceReader& Out) const
	{
		Out = {};
		std::filesystem::path Path;
		FVirtualResourceReader Candidate;
		if (!FImmutableResourceStore(Root).Resolve(VirtualResourcePath(Identity), false, Path)
			|| !Candidate.OpenPhysical(Path, Identity, Limits) || !Candidate.VerifyAll()) return false;
		Out = std::move(Candidate);
		return true;
	}

	[[nodiscard]] EVirtualResourcePublication Publish(FVirtualResourceId Identity,
		std::span<const std::byte> Image) const
	{
		if (!Identity.IsValid() || Image.empty()
			|| Image.size() > static_cast<std::uint64_t>((std::numeric_limits<std::streamsize>::max)()))
			return EVirtualResourcePublication::InvalidInput;
		return PublishObject(Identity, {}, [Image](const auto& File)
		{
			return FImmutableResourceStore::WriteImage(File, Image);
		});
	}

	/// Copy, never link, from a separate cache. Verify the staged bytes against the
	/// requested revision before the final hard link makes them visible to other readers.
	[[nodiscard]] EVirtualResourcePublication PublishFrom(const FVirtualResourceCache& Source,
		const FVirtualResourceId& Identity, const FContentHash256& DirectoryHash) const
	{
		using EResult = EVirtualResourcePublication;
		if (!Identity.IsValid() || !DirectoryHash.IsValid()) return EResult::InvalidInput;
		FVirtualResourceReader Existing;
		if (OpenVerified(Identity, Existing))
			return DirectoryHash == Existing.GetDirectory()->DirectoryHash ? EResult::AlreadyPresent : EResult::Conflict;
		std::filesystem::path Input;
		if (!FImmutableResourceStore(Source.Root).Resolve(VirtualResourcePath(Identity), false, Input))
			return EResult::Failed;
		return PublishObject(Identity, DirectoryHash, [&](const auto& File)
		{
			std::error_code Error;
			return std::filesystem::copy_file(Input, File, Error) && !Error;
		});
	}

private:
	template<class TWrite>
	[[nodiscard]] EVirtualResourcePublication PublishObject(FVirtualResourceId Identity,
		FContentHash256 Expected, TWrite Write) const
	{
		using EResult = EVirtualResourcePublication;
		return FImmutableResourceStore(Root).Publish(VirtualResourcePath(Identity), Write,
			[&](const auto& Path, bool bWinner)
			{
				FVirtualResourceReader Reader;
				if (!Reader.OpenPhysical(Path, Identity, Limits) || !Reader.VerifyAll())
					return bWinner ? EResult::Failed : EResult::InvalidInput;
				const auto& Hash = Reader.GetDirectory()->DirectoryHash;
				// Directory hash covers every stored and logical hash, length and offset.
				if (Expected.IsValid() && Hash != Expected) return EResult::Conflict;
				Expected = Hash;
				return bWinner ? EResult::AlreadyPresent : EResult::Published;
			});
	}

	std::filesystem::path Root;
	FVirtualResourceLimits Limits;
};
} // namespace Maho
