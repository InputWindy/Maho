/// @file
/// @brief The DETERMINISTIC persistent identity of an imported logical instance and of each of its
///        material-slot runtime parts -- plus the one validation the importer refuses to guess about.
///
/// Why this is a header and not three lines inside `WorldAssets.cpp`: the same derivation is needed by
/// the importer (to register identities), by the project tooling (to name the object a `.mentity` file
/// describes), and by the regression suite (`Tests/`), which must be able to prove the rule holds in a
/// `Runtime` build that contains no editor plugin at all. One implementation, three readers -- and the
/// three can never drift.
///
/// THE RULE (and every property it is required to have):
///   1. **Deterministic and process-independent.** The GUID is a pure 128-bit hash of the identity's own
///      text, so the same `(worldName, instanceId[, slotIndex])` yields the same GUID in every process,
///      on every machine, at every resolution.
///   2. **Import-order independent.** Nothing here reads an array index, a file position, a transform or
///      a runtime handle. Re-sorting `instances[]`, deleting an unrelated instance or streaming the same
///      instance into a second process therefore CANNOT renumber anybody: an identity is a function of
///      the identity text alone.
///   3. **Never zero.** `FEntityGuid::FromName` pushes an all-zero result off the "unset" sentinel, and
///      `KUnidentifiedEntityEditRevision`/`FEntityGuid{}` stay reserved for "this object has no identity".
///   4. **Domain-separated from every other GUID in the engine.** The seed starts with
///      `KInstanceIdentityDomain` and length-prefixes BOTH text fields, so no two different
///      `(world, id)` pairs can concatenate into the same seed (a `'|'` inside an id cannot forge a
///      boundary), and an imported-instance identity can never collide with the handle-derived GUID
///      `GameWorld` invents for an unsaved entity or with a `.mentity`'s own GUID by construction.
///   5. **Traceable across the split.** The MASTER GUID (`slotIndex`-less) names the logical instance and
///      is independent of how many slots it has; a PART GUID is derived from the SAME seed with the slot
///      index as the salt (slot `n` -> salt `n + 1`, `0` reserved for the master). So "which instance does
///      this runtime part belong to" is answerable by recomputation, and adding a material slot to an
///      object never changes the object's own identity.
///
/// Legacy bundles: an instance whose `instanceId` is empty owns NO identity. `DeriveInstanceGuid` then
/// returns an invalid GUID rather than inventing one from the instance's name or position -- a guessed
/// identity is worse than a missing one, because it silently binds an object to the wrong project object
/// after the level is re-authored.
#pragma once

#include <ProjectImporter/ProjectImporterTypes.h>

#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <unordered_set>

namespace Maho::ProjectImport
{

/// @brief The domain tag every imported-instance seed starts with ("version / namespace" of the rule).
///
/// Bump the trailing version only if the derivation itself changes: it is what keeps a future revision of
/// the rule from silently handing every existing object a new identity.
inline constexpr std::string_view KInstanceIdentityDomain = "maho.logical-instance/1";

/// @brief Builds the hash seed of one logical instance (length-prefixed, injective, allocation-owning).
///
/// `"|w<len>:<world>|i<len>:<id>"` after the domain tag: the length prefixes are what make the mapping
/// from `(world, id)` to seed text one-to-one regardless of what characters the two fields contain.
[[nodiscard]] inline std::string MakeInstanceIdentitySeed(std::string_view WorldName,
	std::string_view InstanceId)
{
	std::string Seed;
	Seed.reserve(KInstanceIdentityDomain.size() + WorldName.size() + InstanceId.size() + 24u);
	Seed += KInstanceIdentityDomain;
	Seed += "|w";
	Seed += std::to_string(WorldName.size());
	Seed += ':';
	Seed.append(WorldName);
	Seed += "|i";
	Seed += std::to_string(InstanceId.size());
	Seed += ':';
	Seed.append(InstanceId);
	return Seed;
}

/// @brief The MASTER (logical-instance) GUID: the project object a `.mentity` revision belongs to.
///
/// @param WorldName  The manifest's world name (the project namespace of the identity).
/// @param InstanceId The manifest's `instanceId`. EMPTY means "this bundle declares no identity", and the
///                   answer is an invalid GUID -- never a substituted one.
/// @return A non-zero GUID, or `FEntityGuid{}` when `InstanceId` is empty.
[[nodiscard]] inline Maho::FEntityGuid DeriveInstanceGuid(std::string_view WorldName,
	std::string_view InstanceId)
{
	if (InstanceId.empty())
	{
		return Maho::FEntityGuid{};
	}
	return Maho::FEntityGuid::FromName(MakeInstanceIdentitySeed(WorldName, InstanceId), 0u);
}

/// @brief The PART GUID of one material-slot runtime part of a logical instance.
///
/// Slot `n` uses salt `n + 1`, so a part can never collide with its own master (`salt 0`) and the mapping
/// `slotIndex -> GUID` is injective for every slot index a mesh can carry.
///
/// @return A non-zero GUID, or `FEntityGuid{}` when `InstanceId` is empty (no identity to split).
[[nodiscard]] inline Maho::FEntityGuid DeriveInstanceSlotGuid(std::string_view WorldName,
	std::string_view InstanceId, std::uint32_t SlotIndex)
{
	if (InstanceId.empty())
	{
		return Maho::FEntityGuid{};
	}
	return Maho::FEntityGuid::FromName(MakeInstanceIdentitySeed(WorldName, InstanceId),
		static_cast<std::uint64_t>(SlotIndex) + 1u);
}

/// @brief Refuses a manifest that reuses one non-empty `instanceId` for two different instances.
///
/// A duplicate `instanceId` is not a detail to smooth over: two logical instances claiming one identity
/// means the project document would record edits of object A under object B's GUID, and the world's GUID
/// table would have to either overwrite a live binding or silently keep the first one. Both outcomes are
/// data loss, so the importer reports the conflict and imports NOTHING.
///
/// Both manifest arrays share ONE identity namespace: a static and a skeletal object with the same id are
/// the same logical instance, and claiming it twice is the same conflict.
///
/// @param StaticInstances    `instances[]` as parsed.
/// @param SkeletalInstances  `skeletalInstances[]` as parsed.
/// @param OutDuplicateId     Optional sink: the offending id (unmodified when there is no conflict).
/// @param OutDuplicateSource Optional sink: which side the SECOND occurrence came from (`"instances"` /
///                           `"skeletalInstances"`), so the error names the array to fix.
/// @return `true` when every non-empty id is unique (an all-empty manifest is legal: legacy bundle).
[[nodiscard]] inline bool ValidateInstanceIdentities(
	std::span<const Maho::FProjectInstanceDesc> StaticInstances,
	std::span<const Maho::FProjectInstanceDesc> SkeletalInstances, std::string* OutDuplicateId = nullptr,
	std::string* OutDuplicateSource = nullptr)
{
	std::unordered_set<std::string> Seen;
	Seen.reserve(StaticInstances.size() + SkeletalInstances.size());

	const auto Scan = [&Seen, OutDuplicateId, OutDuplicateSource](
						  std::span<const Maho::FProjectInstanceDesc> Instances,
						  const char* Source) -> bool
	{
		for (const Maho::FProjectInstanceDesc& Instance : Instances)
		{
			if (Instance.InstanceId.empty())
			{
				continue; // legacy / anonymous instance: it declares no identity, so it cannot conflict
			}
			if (!Seen.insert(Instance.InstanceId).second)
			{
				if (OutDuplicateId != nullptr)
				{
					*OutDuplicateId = Instance.InstanceId;
				}
				if (OutDuplicateSource != nullptr)
				{
					*OutDuplicateSource = Source;
				}
				return false;
			}
		}
		return true;
	};

	return Scan(StaticInstances, "instances") && Scan(SkeletalInstances, "skeletalInstances");
}

} // namespace Maho::ProjectImport