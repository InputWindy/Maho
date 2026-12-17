/// Offline oracle for a completed mapping snapshot. UE 5.6 NaniteEncode.cpp:
/// 2529-2554,2637-2667 and NaniteStreamingManager.cpp:1772-1864.
/// No I/O, allocation of device slots, lifetime or runtime draw decisions.
#pragma once

#include <GeometryBuilder/GeometryPagesTypes.h>

#include <algorithm>
#include <span>

namespace Maho::GeometryBuilder::Pages
{

/// Resource identifies an entry in the caller's shared resource table. Each
/// replacement of that entry has a fresh nonzero generation. Instances of the
/// same revision share the entry. A slot generation belongs to just one slot.
struct FInstallResource
{
	U32 Resource = KNone;
	std::uint64_t Generation{};

	bool operator==(const FInstallResource&) const = default;
};

struct FInstallMapping
{
	U32 Slot = KNone;
	std::uint64_t Generation{};

	bool operator==(const FInstallMapping&) const = default;
};

struct FInstallSlot
{
	FInstallResource Owner;
	U32 Page = KNone;
	std::uint64_t Generation{};
};

struct FPartAddress
{
	FInstallMapping Mapping;
	U32 FirstCluster = KNone;

	bool operator==(const FPartAddress&) const = default;
};

struct FInstallSnapshot
{
	FInstallResource Owner;
	std::vector<std::uint8_t> PageReady; // Mapping and all transitive page dependencies.
	std::vector<std::uint8_t> Expanded; // A complete, reachable group.
	std::vector<std::uint8_t> Active; // Finest cut in this snapshot, indexed by cluster.
	std::vector<std::uint8_t> StreamingLeaf; // No reachable finer representation.
	std::vector<FPartAddress> Addresses; // Part targets at flat tree slots. Internal links remain immutable.

	bool operator==(const FInstallSnapshot&) const = default;
};

/// Dir is the verified directory for Owner. Mappings is indexed by resource-local
/// page and contains only completed uploads or empty entries. Slots is the
/// independent pool ownership table at the same submission boundary. Inconsistent
/// snapshots (including stale tickets and missing roots) never replace Out.
/// Re-evaluating from immutable data on eviction restores both fixup tables.
[[nodiscard]] inline bool EvaluateInstall(const FDirectory& Dir, FInstallResource Owner,
	std::span<const FInstallMapping> Mappings, std::span<const FInstallSlot> Slots, FInstallSnapshot& Out)
{
	if (Owner.Resource == KNone || !Owner.Generation || Mappings.size() != Dir.Pages.size()
		|| !Dir.RootPageCount || Dir.RootPageCount > Mappings.size()) return false;

	FInstallSnapshot Next;
	Next.Owner = Owner;
	Next.PageReady.resize(Mappings.size());
	for (std::size_t I = 0; I < Mappings.size(); ++I)
	{
		const auto& M = Mappings[I];
		if (M.Slot == KNone)
		{
			if (M.Generation || I < Dir.RootPageCount) return false;
			continue;
		}
		if (M.Slot >= Slots.size() || !M.Generation) return false;
		const auto& Slot = Slots[M.Slot];
		if (Slot.Owner != Owner || Slot.Page != I || Slot.Generation != M.Generation) return false;

		// Dependencies point strictly backward. Missing siblings never block
		// unrelated groups packed onto this page.
		Next.PageReady[I] = std::ranges::all_of(Dir.Pages[I].Dependencies,
			[&](U32 P) { return Next.PageReady[P] != 0; });
	}

	Next.Active.resize(Dir.Clusters.size());
	Next.StreamingLeaf.resize(Dir.Clusters.size(), 1);
	Next.Expanded.resize(Dir.Groups.size());
	Next.Addresses.resize(Dir.Nodes.size() * 4);
	const auto Expose = [&](const FPart& Part)
	{
		Next.Addresses[Part.TreeSlot] = { Mappings[Part.Page], Part.FirstCluster };
		const auto& Clusters = Dir.Pages[Part.Page].Clusters;
		for (U32 I = 0; I < Part.ClusterCount; ++I) Next.Active[Clusters[Part.FirstCluster + I]] = 1;
	};
	for (const auto& Part : Dir.Parts)
		if (Part.Group == KNone) Expose(Part);

	// Topological order is necessary. A parent's page may already be resident
	// while another member of the coarser group exposing that parent is absent.
	for (std::size_t I = Dir.Groups.size(); I > 0; --I)
	{
		const auto& G = Dir.Groups[I - 1];
		const auto Parents = std::span{ Next.Active }.subspan(G.FirstParent, G.ParentCount);
		const auto Parts = std::span{ Dir.Parts }.subspan(G.FirstPart, G.PartCount);
		if (std::ranges::find(Parents, 0) != Parents.end()
			|| !std::ranges::all_of(Parts, [&](const FPart& Part) { return Next.PageReady[Part.Page] != 0; }))
			continue;

		Next.Expanded[I - 1] = 1;
		std::ranges::fill(Parents, std::uint8_t{});
		std::fill_n(Next.StreamingLeaf.begin() + G.FirstParent, G.ParentCount, std::uint8_t{});
		for (const auto& Part : Parts) Expose(Part);
	}
	Out = std::move(Next);
	return true;
}

} // namespace Maho::GeometryBuilder::Pages
