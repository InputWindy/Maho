#include "TestFramework.h"
#include <GeometryBuilder/GeometryCut.h>

namespace
{
using namespace Maho::GeometryBuilder::Hierarchy;
using Maho::Test::FCaseContext;

// Isolate the cut contract from geometry generation. Group 0 has parents in two
// different coarser groups. Leaves 8/9 skip a pass. Leaf 10 never simplifies.
FHierarchy CutFixture()
{
	FHierarchy H;
	H.Leaves.ClusterCount = 11;
	H.Nodes.resize(17);
	H.Roots = { 10, 15, 16 };
	const auto Group = [&](std::vector<std::uint32_t> Children, std::vector<std::uint32_t> Parents,
		std::uint32_t Level, double Error)
	{
		const auto Id = static_cast<std::uint32_t>(H.Groups.size());
		for (auto C : Children) H.Nodes[C].ConsumingGroup = Id;
		for (auto P : Parents)
		{
			H.Nodes[P].Level = Level;
			H.Nodes[P].Error = Error;
			H.Nodes[P].GeneratingGroup = Id;
		}
		auto& G = H.Groups.emplace_back();
		G.Children = std::move(Children);
		G.Parents = std::move(Parents);
	};
	Group({ 0, 1, 2, 3 }, { 11, 12 }, 1, 1);
	Group({ 4, 5 }, { 13 }, 1, 0);
	Group({ 6, 7 }, { 14 }, 1, 0.5);
	Group({ 8, 11, 13 }, { 15 }, 2, 1);
	Group({ 9, 12, 14 }, { 16 }, 2, 2);
	return H;
}

bool Matches(const FCut& Cut, std::initializer_list<unsigned> Ids, std::initializer_list<unsigned> Expanded)
{
	const auto Equal = [](std::span<const std::uint8_t> Flags, std::initializer_list<unsigned> Expected)
	{
		std::vector<std::uint8_t> Mask(Flags.size());
		for (auto Id : Expected) Mask.at(Id) = 1;
		return std::ranges::equal(Mask, Flags);
	};
	return Equal(Cut.ActiveMask(), Ids) && Equal(Cut.ExpandedMask(), Expanded);
}

void AtomicCut(FCaseContext& Context)
{
	const auto H = CutFixture();
	FCut Cut(H);
	std::array<bool, 17> Resident{};
	Resident.fill(true);
	const auto Ready = [&](std::uint32_t Id) { return Resident[Id]; };
	Resident[13] = false; // Last member absent.
	MAHO_TEST_CHECK(Context, !Cut.TryRefine(3, Ready) && !Cut.TryRefine(5, Ready));
	MAHO_TEST_CHECK(Context, Matches(Cut, { 10, 15, 16 }, {}));
	MAHO_TEST_REQUIRE(Context, Cut.TryRefine(4, Ready));
	MAHO_TEST_CHECK(Context, !Cut.TryRefine(0, Ready) && !Cut.TryRefine(4, Ready));
	MAHO_TEST_CHECK(Context, Matches(Cut, { 9, 10, 12, 14, 15 }, { 4 }));
	Resident[13] = true;
	MAHO_TEST_REQUIRE(Context, Cut.TryRefine(3, Ready) && Cut.TryRefine(0, Ready));
	MAHO_TEST_CHECK(Context, Matches(Cut, { 0, 1, 2, 3, 8, 9, 10, 13, 14 }, { 0, 3, 4 }));
	Resident[12] = false;
	MAHO_TEST_CHECK(Context, !Cut.TryCoarsen(0, Ready) && !Cut.TryCoarsen(4, Ready));
	MAHO_TEST_CHECK(Context, Matches(Cut, { 0, 1, 2, 3, 8, 9, 10, 13, 14 }, { 0, 3, 4 }));
	Resident[12] = true;
	MAHO_TEST_REQUIRE(Context, Cut.TryCoarsen(0, Ready) && Cut.TryCoarsen(4, Ready) && Cut.TryCoarsen(3, Ready));
	MAHO_TEST_CHECK(Context, !Cut.TryCoarsen(0, Ready) && !Cut.TryCoarsen(SIZE_MAX, Ready));
	MAHO_TEST_CHECK(Context, Matches(Cut, { 10, 15, 16 }, {}));
}

// Independently enumerate every downward-closed set of refinements. A cluster
// is visible exactly when its consumer was opened and its generator was not.
void ExhaustiveCut(FCaseContext& Context)
{
	const auto H = CutFixture();
	const auto All = [](auto) { return true; };
	const auto Legal = [&](unsigned Mask, const FCut* Actual)
	{
		for (std::size_t I = 0; I < H.Nodes.size(); ++I)
		{
			const auto& N = H.Nodes[I];
			const bool Exposed = N.ConsumingGroup == UINT32_MAX || (Mask & (1u << N.ConsumingGroup));
			const bool Refined = N.GeneratingGroup != UINT32_MAX && (Mask & (1u << N.GeneratingGroup));
			if (!Exposed && Refined) return false;
			if (Actual && (Actual->ActiveMask()[I] != 0) != (Exposed && !Refined)) return false;
		}
		return true;
	};
	for (unsigned Mask = 0; Mask < (1u << H.Groups.size()); ++Mask)
	{
		if (!Legal(Mask, nullptr)) continue;
		FCut Cut(H);
		for (std::size_t I = H.Groups.size(); I > 0; --I)
			if (Mask & (1u << (I - 1))) MAHO_TEST_REQUIRE(Context, Cut.TryRefine(I - 1, All));
		MAHO_TEST_REQUIRE(Context, Legal(Mask, &Cut));
		for (unsigned I = 0; I < H.Groups.size(); ++I)
		{
			const bool Expanded = (Mask & (1u << I)) != 0;
			const auto Toggle = [I, Expanded](FCut& Trial, const auto& Ready)
			{
				return Expanded ? Trial.TryCoarsen(I, Ready) : Trial.TryRefine(I, Ready);
			};
			const auto& Incoming = Expanded ? H.Groups[I].Parents : H.Groups[I].Children;
			for (auto Absent : Incoming)
			{
				FCut Trial = Cut;
				MAHO_TEST_CHECK(Context, !Toggle(Trial, [Absent](auto Id) { return Id != Absent; }));
				MAHO_TEST_CHECK(Context, Legal(Mask, &Trial)
					&& std::ranges::equal(Trial.ExpandedMask(), Cut.ExpandedMask()));
			}
			FCut Trial = Cut;
			const auto Next = Mask ^ (1u << I);
			const bool Success = Toggle(Trial, All);
			MAHO_TEST_CHECK(Context, Success == Legal(Next, nullptr));
			MAHO_TEST_CHECK(Context, Legal(Success ? Next : Mask, &Trial));
		}
	}
}

void ErrorCut(FCaseContext& Context)
{
	using R = ECutResultType;
	const auto H = CutFixture();
	FCut Cut(H);
	const auto All = [](auto) { return true; };
	const auto Missing = [](auto Id) { return Id != 9; };
	MAHO_TEST_CHECK(Context, Cut.Select(0, Missing) == R::Deferred);
	MAHO_TEST_CHECK(Context, Matches(Cut, { 8, 10, 11, 13, 16 }, { 3 }));
	MAHO_TEST_CHECK(Context, Cut.Select(0, All) == R::Complete);
	MAHO_TEST_CHECK(Context, Matches(Cut, { 0, 1, 2, 3, 6, 7, 8, 9, 10, 13 }, { 0, 2, 3, 4 }));
	// A zero-error parent satisfies threshold zero. Explicit expansion recovers
	// all original leaves even in exact reductions.
	MAHO_TEST_REQUIRE(Context, Cut.TryRefine(1, All));
	MAHO_TEST_CHECK(Context, Matches(Cut, { 0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10 }, { 0, 1, 2, 3, 4 }));
	MAHO_TEST_CHECK(Context, Cut.Select(2, [](auto Id) { return Id != 12; }) == R::Deferred);
	MAHO_TEST_CHECK(Context, Matches(Cut, { 0, 1, 2, 3, 8, 9, 10, 13, 14 }, { 0, 3, 4 }));
	MAHO_TEST_CHECK(Context, Cut.Select(1, All) == R::Complete);
	MAHO_TEST_CHECK(Context, Matches(Cut, { 9, 10, 12, 14, 15 }, { 4 }));
	MAHO_TEST_CHECK(Context, Cut.Select(std::nextafter(1., 0.), All) == R::Complete);
	MAHO_TEST_CHECK(Context, Matches(Cut, { 0, 1, 2, 3, 8, 9, 10, 13, 14 }, { 0, 3, 4 }));
	for (double D : { -1., std::numeric_limits<double>::infinity(), std::numeric_limits<double>::quiet_NaN() })
		MAHO_TEST_CHECK(Context, Cut.Select(D, All) == R::Invalid);
	MAHO_TEST_CHECK(Context, Matches(Cut, { 0, 1, 2, 3, 8, 9, 10, 13, 14 }, { 0, 3, 4 }));
	MAHO_TEST_CHECK(Context, Cut.Select(2, All) == R::Complete && Matches(Cut, { 10, 15, 16 }, {}));
}

} // namespace

MAHO_TEST_CASE("GeometryCut.Atomic", AtomicCut)
MAHO_TEST_CASE("GeometryCut.Error", ErrorCut)
MAHO_TEST_CASE("GeometryCut.Exhaustive", ExhaustiveCut)
