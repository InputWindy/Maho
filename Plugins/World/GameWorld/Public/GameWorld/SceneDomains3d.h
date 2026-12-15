/// @file Absolute search over independently published, anchored local catalogs.
/// See docs/ME05_DOMAINS.md for coordinate, lifetime and publication rules.
#pragma once

#include <GameWorld/SceneProxy.h>
#include <WorldPartition/WorldSpace.h>

namespace Maho::Simulation
{

/// Process-local registration, invalid after removal or issuing module unload.
class FSceneDomainHandle3d
{
	friend class FSceneDomains3d;
	FEntityGuid Token{};

public:
	[[nodiscard]] bool IsValid() const noexcept { return Token.IsValid(); }
	bool operator==(const FSceneDomainHandle3d&) const noexcept = default;
};

struct FSceneDomainCounters3d
{
	FSpatialCounters Domains{}, Proxies{};
};

/// Borrow only inside a visitor. Proxy transforms, boxes and backend hits stay local.
struct FSceneDomainView3d
{
	FSceneDomainHandle3d Handle;
	FVec3d Anchor;
	std::uint64_t Revision;
	const FSceneCatalog& Catalog;

	[[nodiscard]] FBox3d AbsoluteBounds(const FSceneProxy& P) const noexcept
	{
		return { Anchor + P.Bounds.Min, Anchor + P.Bounds.Max };
	}

	/// Nearest local hit. Start and End replace the relative endpoints in Settings.
	/// Use TryWorldAbsolute({ D.Anchor }, Hit.Point, Out) for a checked absolute point.
	[[nodiscard]] FSpatialHit Cast(EProxyType Type, FVec3d Start, FVec3d End, FSpatialQuery Settings = {}) const
	{
		const FWorldOriginState Frame{ Anchor };
		if (!TryWorldRelative(Frame, Start, Settings.Start) || !TryWorldRelative(Frame, End, Settings.End)
			|| (Start != End && FVec3d::FromFloat(Settings.Start) == FVec3d::FromFloat(Settings.End)))
		{
			FSpatialHit Failure;
			Failure.StatusType = ESpatialStatusType::InvalidRequest;
			Failure.Revision = Revision;
			return Failure;
		}
		if (!Settings.RequiredRevision) { Settings.RequiredRevision = Revision; }
		return Catalog.Query(Type, { ESpatialOperationType::Nearest, Settings });
	}
};

/// Exclusive publication and observer changes, then concurrent read-only queries.
/// All catalogs use this world's identity. Each catalog has one fixed storage frame.
class FSceneDomains3d
{
	static constexpr auto KNone = static_cast<std::size_t>(-1);

	struct FEntry
	{
		FSceneCatalog::FDomainLink Link;
		FSceneDomainHandle3d Handle;
		FVec3d Anchor;
		std::uint64_t Revision{};
		std::size_t Leaf = KNone;

		void Acknowledge() noexcept
		{
			if (Link.bStale) { --*Link.Pending; }
			Link.bStale = false;
		}

		~FEntry()
		{
			Acknowledge();
			if (Link.Source) { Link.Source->DomainLink = nullptr; }
		}
	};

	// Writers and destruction require a phase barrier. This guard additionally
	// rejects reentrant mutations, including publication of a different catalog.
	struct FReadScope
	{
		std::atomic_size_t& Count;
		explicit FReadScope(std::atomic_size_t& Readers) : Count(Readers)
		{
			Count.fetch_add(1, std::memory_order_relaxed);
		}
		~FReadScope() { Count.fetch_sub(1, std::memory_order_relaxed); }
	};

public:
	explicit FSceneDomains3d(FEntityGuid World) : WorldId(World) {}
	FSceneDomains3d(const FSceneDomains3d&) = delete;
	FSceneDomains3d& operator=(const FSceneDomains3d&) = delete;

	[[nodiscard]] std::size_t Size() const noexcept { return Entries.size(); }
	[[nodiscard]] FEntityGuid World() const noexcept { return WorldId; }
	[[nodiscard]] std::size_t Pending() const noexcept { return Stale; }
	[[nodiscard]] std::size_t ReservedBytes() const noexcept { return Directory.Bytes + Tree.ReservedBytes(); }
	[[nodiscard]] FWorldOriginState Observer() const noexcept { return View; }

	[[nodiscard]] bool SetObserver(FVec3d Origin) noexcept
	{
		if (Reading() || !Representable(Origin)) { return false; }
		if (Origin == View.Origin) { return true; }
		if (View.RebaseCount == (std::numeric_limits<std::uint64_t>::max)()) { return false; }
		View.Origin = Origin;
		++View.RebaseCount;
		return true;
	}

	/// Register after catalog publication. Empty domains still subscribe to changes.
	[[nodiscard]] FSceneDomainHandle3d Register(const FSceneCatalog& Catalog, FVec3d Anchor) try
	{
		std::optional<FBox3d> Bounds;
		if (Reading() || Catalog.DomainLink || Catalog.World() != WorldId || !Catalog.Revision()
			|| !Project(Catalog, Anchor, Bounds) || !Tree.Reserve(Size() + 1)) { return {}; }
		const auto Key = Issue();
		if (!Key.IsValid()) { return {}; }
		auto& E = Entries.try_emplace(Key).first->second;
		E.Handle.Token = Key;
		E.Anchor = Anchor;
		E.Link = { &Catalog, &Readers, &Stale };
		Catalog.DomainLink = &E.Link;
		Commit(E, Bounds);
		return E.Handle;
	}
	catch (const std::bad_alloc&) { return {}; }
	catch (const std::length_error&) { return {}; }

	/// A rejected refresh leaves the invalidation outstanding. Repair and retry, or remove.
	[[nodiscard]] bool Update(FSceneDomainHandle3d H, const FSceneCatalog& Catalog) noexcept
	{
		if (Reading()) { return false; }
		const auto It = Entries.find(H.Token);
		if (It == Entries.end() || It->second.Link.Source != &Catalog) { return false; }
		auto& E = It->second;
		if (!E.Link.bStale) { return true; }
		std::optional<FBox3d> Bounds;
		if (!Project(Catalog, E.Anchor, Bounds)) { return false; }
		Commit(E, Bounds);
		return true;
	}

	[[nodiscard]] bool Remove(FSceneDomainHandle3d H) noexcept
	{
		if (Reading()) { return false; }
		const auto It = Entries.find(H.Token);
		if (It == Entries.end()) { return false; }
		if (It->second.Leaf != KNone) { Tree.Remove(It->second.Leaf); }
		Entries.erase(It);
		return true;
	}

	/// Closed absolute AABB, all lanes. No callbacks on invalid input or stale roots.
	template<class FVisit>
	[[nodiscard]] bool Candidates(FBox3d Area, const FVisit& Visit, FSceneDomainCounters3d* Counters = nullptr) const
	{
		if (Stale || !Area.IsValid()) { return false; }
		const FReadScope Scope(Readers);
		Tree.Visit(0.0, Counters ? &Counters->Domains : nullptr,
			[&](const FBox3d& B) { return Area.Intersects(B) ? 0.0 : 1.0; },
			[&](std::size_t Ref)
			{
				if (Counters) { ++Counters->Domains.Candidates; }
				const auto& E = *reinterpret_cast<const FEntry*>(Ref);
				const FSceneDomainView3d D{ E.Handle, E.Anchor, E.Revision, *E.Link.Source };
				Visit(D);
				return false;
			});
		return true;
	}

	/// Closed overlap against each published box translated into absolute double.
	template<class FVisit>
	[[nodiscard]] bool Region(EProxyType Type, FBox3d Area, const FVisit& Visit,
		FSceneDomainCounters3d* Counters = nullptr) const
	{
		if (Type > EProxyType::Audio) { return false; }
		return Candidates(Area, [&](const FSceneDomainView3d& D)
		{
			const FBox3d Local{ Lower(Area.Min, D.Anchor), -Lower(-Area.Max, -D.Anchor) };
			D.Catalog.Region(Type, Local, [&](const FSceneProxy& P)
			{
				if (Area.Intersects(D.AbsoluteBounds(P))) { Visit(D, P); }
			}, Counters ? &Counters->Proxies : nullptr);
		}, Counters);
	}

private:
	[[nodiscard]] bool Reading() const noexcept { return Readers.load(std::memory_order_relaxed) != 0; }

	static FEntityGuid Issue() noexcept
	{
		static std::atomic<std::uint64_t> Next{ 1 };
		auto V = Next.load(std::memory_order_relaxed);
		while (V && !Next.compare_exchange_weak(V, ProxyDetail::Successor(V), std::memory_order_relaxed)) {}
		return V ? FEntityGuid{ reinterpret_cast<std::uintptr_t>(&Next), V } : FEntityGuid{};
	}

	// At most one world round-trip budget between adjacent absolute doubles.
	// The maximum spacing in a closed interval occurs at one of its endpoints.
	static bool Representable(FVec3d P) noexcept
	{
		// At positive powers of two the spacing is X * epsilon. Compute
		// the first failing bin once, outside the observer hot path.
		constexpr double Limit = []
		{
			constexpr auto Epsilon = std::numeric_limits<double>::epsilon();
			static_assert(std::numeric_limits<double>::radix == 2 && WorldSpaceDetail::KMaxRoundTripError >= Epsilon);
			double X = 1;
			while (X * Epsilon <= WorldSpaceDetail::KMaxRoundTripError) { X *= 2; }
			return X;
		}();
		return std::abs(P.X) < Limit && std::abs(P.Y) < Limit && std::abs(P.Z) < Limit;
	}

	static bool Project(const FSceneCatalog& Catalog, FVec3d Anchor, std::optional<FBox3d>& Bounds) noexcept
	{
		if (!Representable(Anchor)) { return false; }
		for (const auto& Lane : Catalog.State->Regions)
		{
			if (const auto* B = Lane.RootBounds())
			{
				if (Bounds) { Bounds->Encapsulate(*B); }
				else { Bounds = *B; }
			}
		}
		if (!Bounds) { return true; }
		Bounds->Min += Anchor;
		Bounds->Max += Anchor;
		return Representable(Bounds->Min) && Representable(Bounds->Max);
	}

	// Round the query outwards BEFORE subtracting. Even a whole interval of
	// small offsets can round to the anchor. Round-to-nearest subtraction
	// is monotone, so a representable local endpoint cannot be cut off.
	static FVec3d Lower(FVec3d P, FVec3d Anchor) noexcept
	{
		const auto Down = [](double X)
		{
			constexpr auto Lowest = (std::numeric_limits<double>::lowest)();
			return std::nextafter(X, Lowest);
		};
		return FVec3d{ Down(P.X), Down(P.Y), Down(P.Z) } - Anchor;
	}

	void Commit(FEntry& E, const std::optional<FBox3d>& Bounds) noexcept
	{
		if (Bounds)
		{
			if (E.Leaf == KNone) { E.Leaf = Tree.Insert(reinterpret_cast<std::size_t>(&E), *Bounds); }
			else { Tree.Refit(E.Leaf, *Bounds); }
		}
		else if (E.Leaf != KNone)
		{
			Tree.Remove(E.Leaf);
			E.Leaf = KNone;
		}
		E.Revision = E.Link.Source->Revision();
		E.Acknowledge();
	}

	const FEntityGuid WorldId;
	FWorldOriginState View{};
	mutable std::atomic_size_t Readers{};
	std::size_t Stale{};
	SpatialDetail::FDynamicSpatialTree Tree;
	ProxyDetail::FPoolSource Directory;
	std::pmr::map<FEntityGuid, FEntry> Entries{ &Directory };
};

} // namespace Maho::Simulation
