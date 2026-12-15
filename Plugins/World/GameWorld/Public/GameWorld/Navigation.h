/// @file Versioned directed routes and confirmed-position following. See docs/AI_NAVIGATION.md.
#pragma once

#include <WorldPartition/WorldPartitionTypes.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <limits>
#include <memory>
#include <span>
#include <tuple>
#include <vector>

namespace Maho::Simulation
{

struct FNavigationEdge
{
	std::uint32_t From{}, To{}, Cost{};
};

struct FNavigationRequest
{
	std::uint64_t Revision{}, RequestId{};
	std::uint32_t Start{}, Goal{};
	bool operator==(const FNavigationRequest&) const = default;
};

namespace NavigationDetail
{
struct FPublication {};
using FToken = std::shared_ptr<const FPublication>;
} // namespace NavigationDetail

class FNavigationGraph
{
	friend class FNavigationSearch;
	friend class FNavigationFollower;

	struct FArc { std::uint32_t To, Cost; };
	std::vector<FVec3> Points;
	std::vector<std::size_t> Offsets;
	std::vector<FArc> Arcs;
	NavigationDetail::FToken Token;
	std::uint64_t Version{};

public:
	[[nodiscard]] std::uint64_t Revision() const noexcept { return Token ? Version : 0; }

	/// Node identity is the index in Positions, scoped to this publication.
	[[nodiscard]] bool Build(std::span<const FVec3> Positions, std::span<const FNavigationEdge> Edges,
		std::uint64_t NewRevision)
	{
		if (NewRevision <= Revision() || Positions.empty()
			|| Positions.size() > (std::numeric_limits<std::uint32_t>::max)()) { return false; }
		for (auto P : Positions) { if (!FVec3d::FromFloat(P).IsFinite()) { return false; } }
		for (auto E : Edges) { if (E.From >= Positions.size() || E.To >= Positions.size()) { return false; } }

		std::vector<FNavigationEdge> Ordered(Edges.begin(), Edges.end());
		std::sort(Ordered.begin(), Ordered.end(), [](auto A, auto B)
		{
			return std::tie(A.From, A.To, A.Cost) < std::tie(B.From, B.To, B.Cost);
		});
		FNavigationGraph Next;
		Next.Points.assign(Positions.begin(), Positions.end());
		Next.Offsets.reserve(Positions.size() + 1);
		Next.Arcs.reserve(Edges.size());
		for (std::size_t I = 0; I < Positions.size(); ++I)
		{
			Next.Offsets.push_back(Next.Arcs.size());
			while (Next.Arcs.size() < Ordered.size() && Ordered[Next.Arcs.size()].From == I)
			{
				const auto E = Ordered[Next.Arcs.size()];
				Next.Arcs.push_back({ E.To, E.Cost });
			}
		}
		Next.Offsets.push_back(Next.Arcs.size());
		Next.Token = std::make_shared<NavigationDetail::FPublication>();
		Next.Version = NewRevision;
		*this = std::move(Next);
		return true;
	}
};

class FNavigationPath
{
	friend class FNavigationSearch;
	friend class FNavigationFollower;
	FNavigationRequest Request{};
	NavigationDetail::FToken Token;
	std::vector<std::uint32_t> Route;

public:
	[[nodiscard]] std::span<const std::uint32_t> Nodes() const noexcept { return Route; }
};

enum class ENavigationStatus : std::uint8_t { InvalidInput, Stale, BudgetExceeded, Unreachable, Found };

struct FNavigationResult
{
	ENavigationStatus Status = ENavigationStatus::InvalidInput;
	std::uint32_t Expanded{};
	std::uint64_t Examined{}, Cost{};
};

/// Worker-local, reusable Dijkstra workspace. GraphAStar.h:371-479 with zero heuristic.
class FNavigationSearch
{
	struct FRecord
	{
		std::uint64_t Cost{};
		std::uint32_t Parent{}, Stamp{};
	};
	struct FEntry
	{
		std::uint64_t Cost;
		std::uint32_t Node;
		bool operator<(const FEntry& B) const noexcept
		{
			return std::tie(Cost, Node) > std::tie(B.Cost, B.Node);
		}
	};
	std::vector<FRecord> Records;
	std::vector<FEntry> Open;
	std::uint32_t Stamp{};

public:
	/// Failure leaves Path intact. Count the goal pop, omit obsolete heap entries.
	[[nodiscard]] FNavigationResult Find(const FNavigationGraph& Graph, FNavigationRequest Request,
		std::uint32_t MaxExpanded, FNavigationPath& Path,
		std::uint64_t MaxExamined = (std::numeric_limits<std::uint64_t>::max)())
	{
		using E = ENavigationStatus;
		if (!Graph.Token || !Request.RequestId) { return {}; }
		if (Request.Revision != Graph.Revision()) { return { E::Stale }; }
		if (Request.Start >= Graph.Points.size() || Request.Goal >= Graph.Points.size()) { return {}; }
		if (!MaxExpanded) { return { E::BudgetExceeded }; }

		if (++Stamp == 0)
		{
			Records.clear();
			++Stamp;
		}
		if (Records.size() < Graph.Points.size()) { Records.resize(Graph.Points.size()); }
		Open.clear();
		Open.push_back({ 0, Request.Start });
		Records[Request.Start] = { 0, Request.Start, Stamp };
		FNavigationResult R{ E::BudgetExceeded };
		while (!Open.empty())
		{
			std::pop_heap(Open.begin(), Open.end());
			const auto [Cost, Node] = Open.back();
			Open.pop_back();
			if (Records[Node].Cost != Cost) { continue; }
			if (R.Expanded == MaxExpanded) { return R; }
			++R.Expanded;
			if (Node == Request.Goal)
			{
				std::size_t Count = 1;
				for (auto I = Node; I != Request.Start; I = Records[I].Parent) { ++Count; }
				Path.Route.resize(Count);
				for (auto I = Node; Count; I = Records[I].Parent) { Path.Route[--Count] = I; }
				Path.Request = Request;
				Path.Token = Graph.Token;
				R.Status = E::Found;
				R.Cost = Cost;
				return R;
			}

			for (auto I = Graph.Offsets[Node]; I < Graph.Offsets[Node + 1]; ++I)
			{
				if (R.Examined == MaxExamined) { return R; }
				++R.Examined;
				const auto Arc = Graph.Arcs[I];
				const auto Next = Cost + Arc.Cost;
				auto& Record = Records[Arc.To];
				if (Record.Stamp == Stamp && Next >= Record.Cost) { continue; }
				Record = { Next, Node, Stamp };
				Open.push_back({ Next, Arc.To });
				std::push_heap(Open.begin(), Open.end());
			}
		}
		R.Status = E::Unreachable;
		return R;
	}
};

enum class ENavigationFollowStatus : std::uint8_t { InvalidInput, Stale, Replan, Moving, Arrived, PrecisionLoss };

struct FNavigationMove
{
	ENavigationFollowStatus Status = ENavigationFollowStatus::InvalidInput;
	FVec3 Delta{};
};

/// PathFollowingComponent.cpp:1020-1159. One controller lifetime, one authorized
/// request at a time. Replans require a fresh RequestId even for unchanged goals.
class FNavigationFollower
{
	FNavigationRequest Active{};
	NavigationDetail::FToken Token;
	std::size_t Cursor{};
	bool bReplan{};

public:
	[[nodiscard]] FNavigationMove Update(const FNavigationGraph& Graph, const FNavigationPath& Path,
		FNavigationRequest Request, FVec3 Center, float MaxDistance, float Radius, bool bBlocked) noexcept
	{
		using E = ENavigationFollowStatus;
		using V = FVec3d;
		const auto From = V::FromFloat(Center);
		if (!From.IsFinite() || !std::isfinite(MaxDistance) || MaxDistance < 0
			|| !std::isfinite(Radius) || Radius < 0 || !Request.RequestId) { return {}; }
		const bool New = Request.RequestId > Active.RequestId;
		if (!Graph.Token || Path.Token != Graph.Token || Request != Path.Request
			|| (!New && (Request != Active || Token != Graph.Token))) { return { E::Stale }; }

		auto Next = New ? 0 : Cursor;
		const bool Replan = bBlocked || (!New && bReplan);
		FNavigationMove Move{ Replan ? E::Replan : E::Arrived };
		if (!Replan)
		{
			while (Next < Path.Route.size())
			{
				const auto Offset = V::FromFloat(Graph.Points[Path.Route[Next]]) - From;
				const double Distance = std::sqrt(Offset.LengthSq());
				if (Distance <= Radius) { ++Next; continue; }
				const auto Step = Distance <= MaxDistance ? Offset : Offset * (MaxDistance / Distance);
				Move = { E::Moving, Step.ToFloat() };
				// SolveCharacterPose adds the rounded intent in double before
				// narrowing the centre. An in-range point can still overflow it.
				const auto Predicted = From + V::FromFloat(Move.Delta);
				constexpr auto Limit = (std::numeric_limits<float>::max)();
				if (std::abs(Predicted.X) > Limit || std::abs(Predicted.Y) > Limit || std::abs(Predicted.Z) > Limit)
				{
					return { E::PrecisionLoss };
				}
				// A lost axis can change the first contact even when the others advance.
				const auto End = Predicted.ToFloat();
				if (MaxDistance > 0 && ((Offset.X != 0 && Center.X == End.X)
					|| (Offset.Y != 0 && Center.Y == End.Y) || (Offset.Z != 0 && Center.Z == End.Z)))
				{
					return { E::PrecisionLoss };
				}
				break;
			}
		}
		if (New)
		{
			Active = Request;
			Token = Graph.Token;
		}
		Cursor = Next;
		bReplan = Replan;
		return Move;
	}
};

} // namespace Maho::Simulation
