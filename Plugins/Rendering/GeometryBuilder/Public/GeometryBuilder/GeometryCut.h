/// Offline cut selection and streaming reference. See UE 5.6 ClusterDAG.cpp:949-1023
/// and NaniteEncode.cpp:2529-2555. A replacement belongs to a group, not to one parent.
#pragma once

#include <GeometryBuilder/GeometryHierarchyTypes.h>

namespace Maho::GeometryBuilder::Hierarchy
{

enum class ECutResultType
{
	Complete,
	Deferred, // One or more whole groups retained their previous representation.
	Invalid   // The input error bound was rejected. No group changed.
};

/// Borrows a verified immutable DAG. Each cut owns its own masks. Ready(Id) tests
/// the incoming cluster AND its complete installation dependencies in one stable
/// snapshot. Roots start resident. The caller keeps every active cluster resident.
class FCut
{
public:
	explicit FCut(const FHierarchy& Verified)
		: Dag(Verified), Active(Verified.Nodes.size()), Expanded(Verified.Groups.size())
	{
		for (auto Id : Dag.Roots) Active[Id] = 1;
	}
	FCut(const FHierarchy&&) = delete;

	[[nodiscard]] std::span<const std::uint8_t> ActiveMask() const { return Active; }
	[[nodiscard]] std::span<const std::uint8_t> ExpandedMask() const { return Expanded; }

	template<class TReady>
	[[nodiscard]] bool TryRefine(std::size_t Group, const TReady& Ready)
	{
		return Replace(Group, true, Ready);
	}

	template<class TReady>
	[[nodiscard]] bool TryCoarsen(std::size_t Group, const TReady& Ready)
	{
		return Replace(Group, false, Ready);
	}

	/// Monotone object-space errors and the verified fine-to-coarse topological
	/// order make two linear passes sufficient from any legal starting cut.
	/// An entire equal-error band uses the same strict comparison. Missing data
	/// can defer dependent groups, while independent groups still progress.
	template<class TReady>
	[[nodiscard]] ECutResultType Select(double MaxError, const TReady& Ready)
	{
		if (!std::isfinite(MaxError) || MaxError < 0) return ECutResultType::Invalid;
		const auto WantsChildren = [&](std::size_t Group)
		{
			return Dag.Nodes[Dag.Groups[Group].Parents.front()].Error > MaxError;
		};
		bool Complete = true;
		for (std::size_t I = 0; I < Expanded.size(); ++I)
			if (Expanded[I] && !WantsChildren(I) && !TryCoarsen(I, Ready)) Complete = false;
		for (std::size_t I = Expanded.size(); I > 0; --I)
			if (!Expanded[I - 1] && WantsChildren(I - 1) && !TryRefine(I - 1, Ready)) Complete = false;
		return Complete ? ECutResultType::Complete : ECutResultType::Deferred;
	}

private:
	template<class TReady>
	bool Replace(std::size_t Group, bool Refine, const TReady& Ready)
	{
		if (Group >= Expanded.size() || (Expanded[Group] != 0) == Refine) return false;
		const auto& G = Dag.Groups[Group];
		const auto& Remove = Refine ? G.Parents : G.Children;
		const auto& Add = Refine ? G.Children : G.Parents;
		for (auto Id : Remove) if (!Active[Id]) return false;
		for (auto Id : Add) if (Active[Id] || !Ready(Id)) return false;

		// No allocation, readiness query or fallible operation past this point.
		for (auto Id : Remove) Active[Id] = 0;
		for (auto Id : Add) Active[Id] = 1;
		Expanded[Group] = Refine ? 1 : 0;
		return true;
	}

	const FHierarchy& Dag;
	std::vector<std::uint8_t> Active;
	std::vector<std::uint8_t> Expanded;
};

} // namespace Maho::GeometryBuilder::Hierarchy
