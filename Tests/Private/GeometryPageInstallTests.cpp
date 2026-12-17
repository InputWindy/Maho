#include "TestFramework.h"
#include <GeometryBuilder/GeometryPageInstall.h>

namespace
{
using namespace Maho::GeometryBuilder::Pages;
using Maho::Test::FCaseContext;

constexpr FInstallResource Owner{ 16, 4 };

struct FPool
{
	std::vector<FInstallSlot> Slots;
	std::vector<FInstallMapping> Mappings;

	explicit FPool(U32 Pages) : Slots(Pages), Mappings(Pages)
	{
		// Reverse physical order, generations scoped to individual slots.
		for (U32 I = 0; I < Pages; ++I)
		{
			Mappings[I] = { Pages - I - 1, 1 };
			Slots[Mappings[I].Slot] = { Owner, I, 1 };
		}
	}

	bool Evaluate(const FDirectory& D, FInstallSnapshot& Out) const
	{
		return EvaluateInstall(D, Owner, Mappings, Slots, Out);
	}
};

// Isolate the install contract from mesh construction. Group 0's parents
// reside on pages 0 and 2 but exposing the second parent also requires 1
// and 3. Group 1 shares a page with its parent. Leaf 7 is always a root.
FDirectory SplitGroups()
{
	FDirectory D;
	D.RootPageCount = 1;
	D.RootClusterCount = 3;
	D.Clusters.resize(13);
	D.Pages.resize(7);
	D.Nodes.resize(4);
	D.Groups = { { 8, 2, 6, 3 }, { 10, 1, 5, 1 }, { 11, 1, 2, 3 }, { 12, 1, 1, 1 } };
	for (U32 I = 0; I < D.Groups.size(); ++I)
		for (U32 J = 0; J < D.Groups[I].ParentCount; ++J)
			D.Clusters[D.Groups[I].FirstParent + J].GeneratingGroup = I;

	const auto Add = [&](U32 P, U32 G, std::initializer_list<U32> Ids, U32 Target)
	{
		auto& Page = D.Pages[P];
		const auto Part = static_cast<U32>(D.Parts.size());
		Page.Parts.push_back(Part);
		D.Nodes[Target / 4][Target % 4].Part = Part;
		D.Parts.push_back({ G, P, static_cast<U32>(Page.Clusters.size()), static_cast<U32>(Ids.size()), Target });
		for (auto Id : Ids)
		{
			auto& C = D.Clusters[Id];
			C.ConsumingGroup = G;
			C.Page = P;
			C.Slot = static_cast<U32>(Page.Clusters.size());
			Page.Clusters.push_back(Id);
		}
	};
	for (U32 I = 0; I < 3; ++I) D.Nodes[0][I].Node = I + 1;
	Add(0, KNone, { 7, 11, 12 }, 4);
	Add(0, 3, { 9 }, 6);
	Add(1, 2, { 6 }, 14);
	Add(2, 2, { 8 }, 5);
	Add(3, 2, { 10 }, 13);
	Add(3, 1, { 4, 5 }, 8);
	Add(4, 0, { 0 }, 9);
	Add(5, 0, { 1, 2 }, 10);
	Add(6, 0, { 3 }, 12);
	// Page 3 also hosts group 1, whose parent is on that same page.
	// Its two resident parts share no external transport prerequisite.
	for (U32 I = 1; I <= 2; ++I) D.Pages[I].Dependencies = { 0 };
	for (U32 I = 4; I <= 6; ++I) D.Pages[I].Dependencies = { 0, 2 };
	return D;
}

void InstallGroups(FCaseContext& Context)
{
	const auto D = SplitGroups();
	FInstallSnapshot State;
	for (U32 Mask = 0; Mask < 64; ++Mask)
	{
		FPool Pool(7);
		for (U32 P = 1; P < 7; ++P)
			if (!(Mask & (1u << (P - 1)))) Pool.Mappings[P] = {};
		MAHO_TEST_REQUIRE(Context, Pool.Evaluate(D, State));

		const bool Coarse = (Mask & 7) == 7;
		const bool Fine = Mask == 63;
		const std::array<std::uint8_t, 4> Open{ Fine, Coarse, Coarse, true };
		MAHO_TEST_CHECK(Context, State.Owner == Owner && std::ranges::equal(State.Expanded, Open));
		MAHO_TEST_CHECK(Context, State.PageReady.front() == 1);
		for (U32 P = 1; P < 7; ++P)
		{
			const bool Present = (Mask & (1u << (P - 1))) != 0;
			MAHO_TEST_CHECK(Context, (State.PageReady[P] != 0) == (Present && (P <= 3 || (Mask & 2))));
		}
		std::vector<std::uint8_t> Active(13);
		const auto Visible = Fine ? std::vector<U32>{ 0, 1, 2, 3, 4, 5, 6, 7 }
			: Coarse ? std::vector<U32>{ 4, 5, 6, 7, 8, 9 } : std::vector<U32>{ 7, 9, 11 };
		for (auto Id : Visible) Active[Id] = 1;
		MAHO_TEST_CHECK(Context, State.Active == Active);
		std::vector<std::uint8_t> Leaf(13, 1);
		Leaf[8] = Leaf[9] = !Fine;
		Leaf[10] = Leaf[11] = !Coarse;
		Leaf[12] = 0;
		MAHO_TEST_CHECK(Context, State.StreamingLeaf == Leaf);
		std::vector<FPartAddress> Addresses(16);
		for (const auto& Part : D.Parts)
			if (Part.Group == KNone || Open[Part.Group])
				Addresses[Part.TreeSlot] = { Pool.Mappings[Part.Page], Part.FirstCluster };
		MAHO_TEST_CHECK(Context, State.Addresses == Addresses);
	}
}

void InstallGenerations(FCaseContext& Context)
{
	const auto D = SplitGroups();
	FPool Pool(7);
	FInstallSnapshot State;
	MAHO_TEST_REQUIRE(Context, Pool.Evaluate(D, State));
	const auto Complete = State;
	for (U32 P : { 5u, 4u, 6u, 2u, 1u, 3u })
	{
		const auto Old = Pool.Mappings[P];
		Pool.Mappings[P] = {};
		MAHO_TEST_REQUIRE(Context, Pool.Evaluate(D, State));
		MAHO_TEST_CHECK(Context, !State.Expanded[0] && State.StreamingLeaf[8] && State.StreamingLeaf[9]
			&& State.Addresses[10] == FPartAddress{});
		const auto Coarser = State;
		++Pool.Slots[Old.Slot].Generation;
		Pool.Mappings[P] = Old;
		MAHO_TEST_CHECK(Context, !Pool.Evaluate(D, State) && State == Coarser);
		++Pool.Mappings[P].Generation;
		MAHO_TEST_REQUIRE(Context, Pool.Evaluate(D, State));
		MAHO_TEST_CHECK(Context, State.Active == Complete.Active && State.Expanded == Complete.Expanded
			&& State.StreamingLeaf == Complete.StreamingLeaf);
		for (const auto& Part : D.Parts)
			MAHO_TEST_CHECK(Context, State.Addresses[Part.TreeSlot].Mapping == Pool.Mappings[Part.Page]);
	}
	const auto Current = State;
	for (U32 I = 0; I < 8; ++I)
	{
		auto Bad = Pool;
		auto& Slot = Bad.Slots[Bad.Mappings[4].Slot];
		switch (I)
		{
		case 0: Bad.Mappings[0] = {}; break;
		case 1: ++Slot.Owner.Resource; break;
		case 2: ++Slot.Owner.Generation; break;
		case 3: Bad.Mappings[5] = Bad.Mappings[4]; break;
		case 4: Bad.Mappings.pop_back(); break;
		case 5: Bad.Mappings[4].Slot = 7; break;
		case 6: Bad.Mappings[4].Slot = KNone; break;
		case 7: Slot.Generation = Bad.Mappings[4].Generation = 0; break;
		}
		MAHO_TEST_CHECK(Context, !Bad.Evaluate(D, State) && State == Current);
	}
}

void InstallRoots(FCaseContext& Context)
{
	FDirectory D;
	D.RootPageCount = D.RootClusterCount = 1;
	D.Clusters.resize(1);
	D.Pages.emplace_back().Clusters = { 0 };
	D.Pages[0].Parts = { 0 };
	D.Nodes.emplace_back()[0].Part = 0;
	D.Parts.push_back({ KNone, 0, 0, 1, 0 });
	FPool Pool(1);
	FInstallSnapshot State;
	MAHO_TEST_REQUIRE(Context, Pool.Evaluate(D, State));
	MAHO_TEST_CHECK(Context, State.Active == std::vector<std::uint8_t>{ 1 } && State.Expanded.empty()
		&& State.StreamingLeaf == State.Active && State.Addresses.size() == 4
		&& State.Addresses[0].FirstCluster == 0 && State.Addresses[0].Mapping == Pool.Mappings[0]);
	const auto First = State;
	MAHO_TEST_CHECK(Context, Pool.Evaluate(D, State) && State == First);
	Pool.Mappings[0] = {};
	MAHO_TEST_CHECK(Context, !Pool.Evaluate(D, State) && State == First);
}
} // namespace

MAHO_TEST_CASE("GeometryPageInstall.Groups", InstallGroups)
MAHO_TEST_CASE("GeometryPageInstall.Generations", InstallGenerations)
MAHO_TEST_CASE("GeometryPageInstall.Roots", InstallRoots)
