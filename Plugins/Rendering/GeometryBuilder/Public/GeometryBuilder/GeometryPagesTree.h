/// GPAG traversal topology is independent of the reduction DAG. Every leaf
/// names exactly one part, so bounds do not depend on the installation state.
#pragma once

#include <GeometryBuilder/GeometryPagesTypes.h>
#include <GeometryBuilder/GeometryHierarchyValidation.h>

namespace Maho::GeometryBuilder::Pages::Spatial
{
namespace Leaf = GeometryBuilder::Detail;
namespace Dag = Hierarchy::Dag;

inline float Upper(double Metric)
{
	if (!(Metric >= 0 && Metric <= (std::numeric_limits<float>::max)()))
		return (std::numeric_limits<float>::infinity)();
	const auto Rounded = static_cast<float>(Metric);
	return Rounded < Metric ? std::nextafter(Rounded, (std::numeric_limits<float>::infinity)()) : Rounded;
}

inline bool Equal(FVec3 A, FVec3 B)
{
	return A.X == B.X && A.Y == B.Y && A.Z == B.Z;
}

// Use the same outward interval operations as the reduction witnesses. In
// particular a decoded parent must cover the child's already rounded sphere.
inline float Enclose(FVec3 Center, FVec3 Inner, float Radius)
{
	if (Equal(Center, Inner)) return Radius;
	return Upper(Dag::Up(Dag::Distance(Center, Inner) + Radius));
}

inline FVec3 Midpoint(FVec3 Lo, FVec3 Hi)
{
	const auto Mid = [](double A, double B) { return static_cast<float>((A + B) * 0.5); };
	return { Mid(Lo.X, Hi.X), Mid(Lo.Y, Hi.Y), Mid(Lo.Z, Hi.Z) };
}

inline FTreeSlot Combine(std::span<const FTreeSlot> Children, U32 Node)
{
	FTreeSlot Result;
	Result.Node = Node;
	Result.Min = Children.front().Min;
	Result.Max = Children.front().Max;
	Result.MinError = Children.front().MinError;
	auto Lo = Children.front().LodCenter, Hi = Lo;
	for (const auto& S : Children)
	{
		Leaf::Include(Result.Min, Result.Max, S.Min);
		Leaf::Include(Result.Min, Result.Max, S.Max);
		Result.MinError = (std::min)(Result.MinError, S.MinError);
		Result.MaxError = (std::max)(Result.MaxError, S.MaxError);
		Leaf::Include(Lo, Hi, S.LodCenter);
	}
	Result.LodCenter = Midpoint(Lo, Hi);
	for (const auto& S : Children)
		Result.LodRadius = (std::max)(Result.LodRadius, Enclose(Result.LodCenter, S.LodCenter, S.LodRadius));
	return Result;
}

// UE 5.6 NaniteEncode.cpp:953-1002,3262-3351. Geometry boxes are part-local.
// Error ranges and request spans must agree across every part of a group.
inline FTreeSlot PartBounds(const FDirectory& D, U32 Id)
{
	const auto& P = D.Parts[Id];
	const auto& Page = D.Pages[P.Page];
	std::array<FTreeSlot, KMaxClusters> Entries{};
	for (U32 I = 0; I < P.ClusterCount; ++I)
	{
		const auto& C = D.Clusters[Page.Clusters[P.FirstCluster + I]];
		auto& S = Entries[I];
		S.Min = C.Min;
		S.Max = C.Max;
		S.MinError = C.Error;
		S.LodCenter = C.LodCenter;
		S.LodRadius = C.LodRadius;
	}
	auto Result = Combine(std::span(Entries).first(P.ClusterCount), KNone);
	Result.Part = Id;
	if (P.Group == KNone)
	{
		// No coarser replacement exists. Never reject a root by parent error.
		Result.MaxError = (std::numeric_limits<float>::max)();
	}
	else
	{
		const auto& G = D.Groups[P.Group];
		const auto& Parent = D.Clusters[G.FirstParent];
		Result.LodCenter = Parent.LodCenter;
		Result.LodRadius = Parent.LodRadius;
		Result.MaxError = Parent.Error;
		for (U32 I = 0; I < G.PartCount; ++I)
		{
			const auto& S = D.Parts[G.FirstPart + I];
			for (U32 J = 0; J < S.ClusterCount; ++J)
			{
				const auto Child = D.Pages[S.Page].Clusters[S.FirstCluster + J];
				Result.MinError = (std::min)(Result.MinError, D.Clusters[Child].Error);
			}
		}
		const auto Begin = D.Parts[G.FirstPart].Page;
		const auto End = Begin + G.PartCount;
		if (End > D.RootPageCount)
		{
			Result.FirstRequest = (std::max)(Begin, D.RootPageCount);
			Result.RequestCount = End - Result.FirstRequest;
		}
	}
	// Cluster errors were rounded up. For the lower endpoint we need the
	// adjacent representable value toward zero, including subnormal ranges.
	Result.MinError = std::nextafter(Result.MinError, 0.f);
	return Result;
}

inline bool Same(const FTreeSlot& A, const FTreeSlot& B)
{
	return Equal(A.Min, B.Min) && Equal(A.Max, B.Max) && Equal(A.LodCenter, B.LodCenter)
		&& A.MinError == B.MinError && A.MaxError == B.MaxError && A.LodRadius == B.LodRadius
		&& A.Part == B.Part && A.Node == B.Node && A.FirstRequest == B.FirstRequest
		&& A.RequestCount == B.RequestCount;
}

// Nodes precede their children. Check exact inverse fixups, unique ownership
// and subtree metrics in one reverse scan, never recursing on untrusted input.
inline bool CheckTree(const FDirectory& D)
{
	if (D.Nodes.empty() || D.Nodes.size() > KNone / 4) return false;
	std::vector<bool> Seen(D.Nodes.size());
	std::vector<FTreeSlot> Metrics(D.Nodes.size());
	U32 Leaves = 0;
	for (U32 End = static_cast<U32>(D.Nodes.size()); End; --End)
	{
		const U32 Index = End - 1;
		const auto& Node = D.Nodes[Index];
		U32 Used = 0;
		for (U32 Lane = 0; Lane < 4; ++Lane)
		{
			const auto& S = Node[Lane];
			if (!std::isfinite(S.LodRadius)) return false;
			if (S.Part != KNone)
			{
				if (S.Part >= D.Parts.size() || D.Parts[S.Part].TreeSlot != 4 * Index + Lane
					|| !Same(S, PartBounds(D, S.Part))) return false;
				++Leaves;
			}
			else if (S.Node != KNone)
			{
				if (S.Node <= Index || S.Node >= D.Nodes.size() || Seen[S.Node]
					|| !Same(S, Metrics[S.Node])) return false;
				Seen[S.Node] = true;
			}
			else
			{
				if (!Same(S, {})) return false;
				continue;
			}
			if (Used++ != Lane) return false;
		}
		if (!Used || (Used == 1 && (Index || D.Parts.size() != 1))) return false;
		Metrics[Index] = Combine(std::span(Node).first(Used), Index);
	}
	return Leaves == D.Parts.size() && std::find(Seen.begin() + 1, Seen.end(), false) == Seen.end();
}

// UE 5.6 NaniteEncode.cpp:3386-3519. Complete 4-ary tree shape, with two
// binary partitions per level. Sort along every axis for each partition.
// Minimize summed surface areas, then axis number. Stable IDs resolve ties.
inline double HalfArea(std::span<const FTreeSlot> Items)
{
	auto Lo = Items.front().Min, Hi = Items.front().Max;
	for (const auto& S : Items)
	{
		Leaf::Include(Lo, Hi, S.Min);
		Leaf::Include(Lo, Hi, S.Max);
	}
	const auto Size = Leaf::Wide(Hi) - Leaf::Wide(Lo);
	return Size.X * Size.Y + Size.Y * Size.Z + Size.Z * Size.X;
}

inline void Split(std::span<FTreeSlot> Items, U32 Left)
{
	const auto Sort = [&](U32 Axis)
	{
		const auto Key = [&](const FTreeSlot& S)
		{
			const auto Sum = [](double A, double B) { return A + B; };
			const double Center2 = Axis == 0 ? Sum(S.Min.X, S.Max.X)
				: Axis == 1 ? Sum(S.Min.Y, S.Max.Y) : Sum(S.Min.Z, S.Max.Z);
			return std::tuple(Center2, S.Part, S.Node);
		};
		std::sort(Items.begin(), Items.end(), [&](const auto& A, const auto& B) { return Key(A) < Key(B); });
	};
	double Best = (std::numeric_limits<double>::infinity)();
	U32 Chosen = 0;
	for (U32 Axis = 0; Axis < 3; ++Axis)
	{
		Sort(Axis);
		const auto Cost = HalfArea(Items.first(Left)) + HalfArea(Items.subspan(Left));
		if (Cost < Best)
		{
			Best = Cost;
			Chosen = Axis;
		}
	}
	if (Chosen != 2) Sort(Chosen);
}

inline FTreeSlot Join(FDirectory& D, std::span<FTreeSlot> Items, bool WrapSingle = false)
{
	if (Items.size() == 1 && !WrapSingle) return Items.front();
	const auto Count = static_cast<U32>(Items.size());
	std::array<FTreeSlot, 4> Children{};
	if (Count <= 4) std::copy(Items.begin(), Items.end(), Children.begin());
	else
	{
		U32 Top = 4;
		while (Top <= Count / 4) Top *= 4;
		U32 Extra = Count - Top;
		std::array<U32, 4> Sizes{};
		for (U32 End = 4; End; --End)
		{
			const auto Add = (std::min)(Extra, Top - Top / 4);
			Sizes[End - 1] = Top / 4 + Add;
			Extra -= Add;
		}
		const auto Half = Sizes[0] + Sizes[1];
		Split(Items, Half);
		Split(Items.first(Half), Sizes[0]);
		Split(Items.subspan(Half), Sizes[2]);
		U32 Start = 0;
		for (U32 I = 0; I < 4; ++I)
		{
			Children[I] = Join(D, Items.subspan(Start, Sizes[I]));
			Start += Sizes[I];
		}
	}
	const auto Node = static_cast<U32>(D.Nodes.size());
	D.Nodes.push_back(Children);
	return Combine(std::span(Children).first((std::min)(Count, 4u)), Node);
}

// NaniteEncode.cpp:3533-3642. Group parts are already contiguous by descending
// creation pass. First build each level separately, then join the level roots.
inline bool BuildTree(FDirectory& D)
{
	if (D.Parts.empty() || D.Parts.size() > KNone / 4) return false;
	const auto Pass = [&](U32 I)
	{
		const auto G = D.Parts[I].Group;
		return G == KNone ? KNone : D.Clusters[D.Groups[G].FirstParent].Level;
	};
	std::vector<FTreeSlot> Levels, Range;
	for (U32 Start = 0; Start < D.Parts.size(); )
	{
		Range.clear();
		const auto Level = Pass(Start);
		do
		{
			Range.push_back(PartBounds(D, Start++));
		} while (Start < D.Parts.size() && Pass(Start) == Level);
		Levels.push_back(Join(D, Range));
	}
	if (Levels.size() > 1 || D.Nodes.empty()) Join(D, Levels, true);
	// Convert the construction postorder to a root-first GPU layout.
	std::reverse(D.Nodes.begin(), D.Nodes.end());
	for (U32 Node = 0; Node < D.Nodes.size(); ++Node)
		for (U32 Lane = 0; Lane < 4; ++Lane)
		{
			auto& S = D.Nodes[Node][Lane];
			if (S.Part != KNone) D.Parts[S.Part].TreeSlot = Node * 4 + Lane;
			if (S.Node != KNone) S.Node = static_cast<U32>(D.Nodes.size()) - 1 - S.Node;
		}
	return CheckTree(D);
}
} // namespace Maho::GeometryBuilder::Pages::Spatial
