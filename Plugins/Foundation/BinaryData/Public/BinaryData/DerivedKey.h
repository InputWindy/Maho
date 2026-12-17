/// @file
/// @brief Reproducible cache identity from source bytes, settings and named input digests.
#pragma once

#include <BinaryData/ContentHash.h>

#include <algorithm>
#include <vector>

namespace Maho::BinaryData
{

struct FNamedDependency
{
	std::string_view Name;
	FContentHash256 Digest;
};

/// Text fields are exact UTF-8 bytes. Algorithm includes its revision. Source and Settings
/// are digests of the canonical input data, including the empty message for empty settings.
struct FDerivedKeyInput
{
	std::string_view Domain;
	std::uint32_t SchemaVersion = 0;
	std::string_view Algorithm;
	std::string_view Platform;
	FContentHash256 Source;
	FContentHash256 Settings;
	std::span<const FNamedDependency> Dependencies;
};

/// Key format v1 uses LE u32 string lengths, LE digest words in SHA order and a
/// LE u32 dependency count. Names must be unique. Invalid inputs preserve Out.
/// See docs/ue_distill/VirtualGeometryEncoding.md for the UE builder/DDC split.
[[nodiscard]] inline bool BuildDerivedKey(const FDerivedKeyInput& Input, FContentHash256& Out)
{
	const auto ValidName = [](std::string_view Text)
	{
		return !Text.empty() && Text.size() <= UINT32_MAX;
	};
	if (!ValidName(Input.Domain) || !ValidName(Input.Algorithm) || !ValidName(Input.Platform)
		|| Input.SchemaVersion == 0 || !Input.Source.IsValid() || !Input.Settings.IsValid()
		|| Input.Dependencies.size() > UINT32_MAX)
	{
		return false;
	}

	std::vector<FNamedDependency> Ordered(Input.Dependencies.begin(), Input.Dependencies.end());
	for (const FNamedDependency& Dependency : Ordered)
	{
		if (!ValidName(Dependency.Name) || !Dependency.Digest.IsValid())
		{
			return false;
		}
	}
	std::sort(Ordered.begin(), Ordered.end(), [](const FNamedDependency& A, const FNamedDependency& B)
	{
		return A.Name < B.Name;
	});

	FContentHasher Hasher;
	const auto AppendDigest = [&Hasher](const FContentHash256& Digest)
	{
		for (std::uint64_t Word : Digest.Words)
		{
			Hasher.AppendU64(Word);
		}
	};
	Hasher.AppendText("Maho.DerivedKey.v1");
	Hasher.AppendText(Input.Domain);
	Hasher.AppendU32(Input.SchemaVersion);
	Hasher.AppendText(Input.Algorithm);
	Hasher.AppendText(Input.Platform);
	AppendDigest(Input.Source);
	AppendDigest(Input.Settings);
	Hasher.AppendU32(static_cast<std::uint32_t>(Ordered.size()));
	std::string_view Previous;
	for (const FNamedDependency& Dependency : Ordered)
	{
		if (Dependency.Name == Previous)
		{
			return false;
		}
		Hasher.AppendText(Dependency.Name);
		AppendDigest(Dependency.Digest);
		Previous = Dependency.Name;
	}
	Out = Hasher.Finalize256();
	return true;
}

} // namespace Maho::BinaryData
