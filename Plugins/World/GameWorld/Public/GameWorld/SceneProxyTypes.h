/// @file Immutable world resources and independent fixed-width ECS declarations.
#pragma once

#include <GameWorld/SimulationGeometry.h>
#include <GameWorld/WorldObjects.h>

#include <atomic>
#include <memory>

namespace Maho::Simulation
{

enum class EProxyType : std::uint8_t { Collision, Trigger, Render, Navigation, Audio };

namespace ProxyDetail
{
// Zero is an absorbing exhaustion marker. Only fresh slots start at one.
template<class T>
constexpr T Successor(T N) noexcept
{
	return !N || N == (std::numeric_limits<T>::max)() ? T{} : N + 1;
}
} // namespace ProxyDetail

/// Local handles expire with the library. The generation domain distinguishes
/// issuing modules. As with ECS handles, discard all handles on module unload.
template<class T>
class TProxyHandle
{
public:
	TProxyHandle() = default;
	[[nodiscard]] bool IsValid() const noexcept { return Generation != 0; }
	bool operator==(const TProxyHandle&) const = default;

private:
	friend class FProxyLibrary;
	TProxyHandle(std::uintptr_t InDomain, std::uint32_t InGeneration, std::uint32_t InIndex, std::uint64_t InVersion)
		: Domain(InDomain), Generation(InGeneration), Index(InIndex), Version(InVersion) {}

	std::uintptr_t Domain{};
	std::uint32_t Generation{};
	std::uint32_t Index{};
	std::uint64_t Version{};
};

using FProxyShapeHandle = TProxyHandle<struct FProxyShape>;
using FProxySetHandle = TProxyHandle<struct FProxyBinding>;

struct FProxyBinding
{
	FProxyShapeHandle Shape{};
	std::uint32_t Slot{};
	FTransform Local{};
};

struct FProxyShape
{
	ESpatialGeometryType Type{};
	FBox3d Bounds{};
	FSpatialTriangle Triangle{};
	FSpatialMeshKey Mesh{};
	std::vector<FSpatialTriangle> Faces;
};

/// Materialized bridge from the world's logical-object directory to ECS.
/// A registry with no external directory can own its identity directly.
struct FProxyOwner
{
	FEntityGuid Id{};
	std::uint32_t Part{};

	[[nodiscard]] bool Matches(const FWorldObjects& Objects, FEntity Entity) const
	{
		const auto* Object = Objects.Find(Entity);
		return Object && Object->Id == Id && Part < Object->Parts.size() && Object->Parts[Part] == Entity;
	}
};

template<EProxyType Purpose>
struct TProxyComponent
{
	static constexpr EProxyType Type = Purpose;
	FProxySetHandle Set{};
	std::uint32_t Channels = KAllChannels;
	bool bEnabled = true;
};

using FCollisionProxy = TProxyComponent<EProxyType::Collision>;
using FTriggerProxy = TProxyComponent<EProxyType::Trigger>;
using FRenderProxy = TProxyComponent<EProxyType::Render>;
using FNavigationProxy = TProxyComponent<EProxyType::Navigation>;
using FAudioProxy = TProxyComponent<EProxyType::Audio>;
static_assert(CComponent<FProxyOwner> && CComponent<FCollisionProxy> && CComponent<FTriggerProxy>
	&& CComponent<FRenderProxy> && CComponent<FNavigationProxy> && CComponent<FAudioProxy>);

struct FProxyResourceStats
{
	std::size_t LiveShapes{}, LiveSets{}, ShapeSlots{}, SetSlots{}, PendingShapes{}, PendingSets{};
	std::size_t Records{}, Rows{}, FreedShapes{}, FreedSets{}, TrackingBytes{};
	bool bRebuilt{};
};

/// Immutable payloads. The creator releases its ownership once. Pins from
/// bindings, the registry and older catalog publications survive Release().
class FProxyLibrary
{
	static constexpr auto KMax = (std::numeric_limits<std::uint32_t>::max)();

	// One intrusive link per slot. Waiting for pins, queued for collection
	// and available for reuse are distinct states. Neither enqueue nor drain
	// allocates. Moving metadata never moves a borrowed payload.
	template<class T>
	struct TPool
	{
		struct FSlot
		{
			std::unique_ptr<T> Value;
			std::uint64_t Version{}, Pins{};
			std::uint32_t Link = KMax;
			bool bReleased{}, bQueued{};
		};

		std::vector<FSlot> Slots;
		std::uint32_t Free = KMax, Candidates = KMax;
		std::size_t Live{}, Pending{};

		std::uint32_t Add(T Value)
		{
			if (Free == KMax && Slots.size() == KMax) { return KMax; }
			auto Payload = std::make_unique<T>(std::move(Value));
			const auto I = Free == KMax ? static_cast<std::uint32_t>(Slots.size()) : Free;
			if (Free == KMax) { Slots.emplace_back(); }
			auto& S = Slots[I];
			Free = S.Link;
			S.Link = KMax;
			S.Value = std::move(Payload);
			S.bReleased = false;
			S.Version = S.Version ? ProxyDetail::Successor(S.Version) : 1;
			++Live;
			return I;
		}

		void EnqueueIfUnused(std::uint32_t I) noexcept
		{
			auto& S = Slots[I];
			if (S.bReleased && !S.Pins && !S.bQueued)
			{
				S.bQueued = true;
				S.Link = Candidates;
				Candidates = I;
			}
		}

		void Unpin(std::uint32_t I) noexcept
		{
			if (!--Slots[I].Pins) { EnqueueIfUnused(I); }
		}

		bool Release(std::uint32_t I) noexcept
		{
			if (Slots[I].bReleased) { return false; }
			Slots[I].bReleased = true;
			++Pending;
			EnqueueIfUnused(I);
			return true;
		}

		template<class FDrop>
		std::size_t Drain(FDrop Drop) noexcept
		{
			const auto Before = Live;
			while (Candidates != KMax)
			{
				const auto I = Candidates;
				auto& S = Slots[I];
				Candidates = S.Link;
				S.bQueued = false;
				S.Link = KMax;
				if (S.Pins) { continue; } // Reacquired before the exclusive barrier.
				Drop(*S.Value);
				S.Value.reset();
				--Pending;
				--Live;
				if (ProxyDetail::Successor(S.Version))
				{
					S.Link = Free;
					Free = I;
				}
			}
			return Before - Live;
		}
	};

public:
	explicit FProxyLibrary(FEntityGuid InWorld) : WorldId(InWorld) {}
	FProxyLibrary(const FProxyLibrary&) = delete;
	FProxyLibrary& operator=(const FProxyLibrary&) = delete;

	[[nodiscard]] FEntityGuid World() const noexcept { return WorldId; }

	/// ECS pins are tracked for a single registry, even across Clear().
	[[nodiscard]] bool TryBindRegistry(const IECSRegistry& Source) noexcept
	{
		if (!Registry) { Registry = &Source; }
		return Registry == &Source;
	}

	[[nodiscard]] FProxyShapeHandle AddBox(FVec3 Min, FVec3 Max)
	{
		const auto Box = FSpatialShape::Box(WorldId, Min, Max);
		if (!SpatialDetail::Usable(Box)) { return {}; }
		FProxyShape Shape;
		Shape.Type = ESpatialGeometryType::Box;
		Shape.Bounds = SpatialDetail::Bounds(Box);
		return Store(std::move(Shape));
	}

	[[nodiscard]] FProxyShapeHandle AddTriangle(FVec3 A, FVec3 B, FVec3 C)
	{
		const auto Triangle = FSpatialShape::Triangle(WorldId, A, B, C);
		if (!SpatialDetail::Usable(Triangle)) { return {}; }
		FProxyShape Shape;
		Shape.Type = ESpatialGeometryType::Triangle;
		Shape.Bounds = SpatialDetail::Bounds(Triangle);
		Shape.Triangle = { A, B, C };
		return Store(std::move(Shape));
	}

	[[nodiscard]] FProxyShapeHandle AddMesh(std::span<const FSpatialTriangle> Faces)
	{
		if (Faces.empty() || Faces.size() > KMax) { return {}; }
		FProxyShape Shape;
		Shape.Type = ESpatialGeometryType::Mesh;
		const auto First = FVec3d::FromFloat(Faces.front().A);
		Shape.Bounds = { First, First };
		for (const auto& Face : Faces)
		{
			const auto T = FSpatialShape::Triangle(WorldId, Face.A, Face.B, Face.C);
			if (!SpatialDetail::Usable(T)) { return {}; }
			Shape.Bounds.Encapsulate(SpatialDetail::Bounds(T));
		}
		Shape.Faces.assign(Faces.begin(), Faces.end());
		return Store(std::move(Shape));
	}

	[[nodiscard]] FProxySetHandle AddSet(std::span<const FProxyBinding> Entries)
	{
		if (!Generation || Entries.empty() || Entries.size() > KMax) { return {}; }
		std::vector<FProxyBinding> Sorted(Entries.begin(), Entries.end());
		std::ranges::sort(Sorted, {}, &FProxyBinding::Slot);
		for (std::size_t I = 0; I < Sorted.size(); ++I)
		{
			const auto& Entry = Sorted[I];
			const auto& L = Entry.Local;
			if (!Find(Entry.Shape) || (I && Sorted[I - 1].Slot == Entry.Slot)
				|| !FVec3d::FromFloat(L.Position).IsFinite() || !FVec3d::FromFloat(L.RotationEuler).IsFinite()
				|| !FVec3d::FromFloat(L.Scale).IsFinite() || !L.Scale.X || !L.Scale.Y || !L.Scale.Z)
			{
				return {};
			}
		}
		const auto I = Sets.Add(std::move(Sorted));
		if (I == KMax) { return {}; }
		// At most KMax sets of KMax entries each fit in a 64-bit pin count.
		for (const auto& B : *Sets.Slots[I].Value) { ++Shapes.Slots[B.Shape.Index].Pins; }
		return { Domain, Generation, I, Sets.Slots[I].Version };
	}

	[[nodiscard]] const FProxyShape* Find(FProxyShapeHandle H) const noexcept
	{
		return Owns(H, Shapes) ? Shapes.Slots[H.Index].Value.get() : nullptr;
	}

	[[nodiscard]] std::span<const FProxyBinding> Find(FProxySetHandle H) const noexcept
	{
		if (!Owns(H, Sets)) { return {}; }
		return *Sets.Slots[H.Index].Value;
	}

	[[nodiscard]] bool Release(FProxyShapeHandle H) noexcept { return Owns(H, Shapes) && Shapes.Release(H.Index); }
	[[nodiscard]] bool Release(FProxySetHandle H) noexcept { return Owns(H, Sets) && Sets.Release(H.Index); }

	/// Optional warm-up and continuous journal consumption. This never frees
	/// payloads, including when another catalog is older than the registry.
	[[nodiscard]] bool TrackBindings(IECSRegistry& Source)
	{
		Last = {};
		if (Registry && Registry != &Source) { return false; }
		const auto Window = Source.ReadChanges(Consumed);
		if (Window.Status != EChangeStatusType::Ready && Window.Status != EChangeStatusType::Rebuild)
		{
			return false;
		}
		Registry = &Source;
		Sync(Source, Window);
		return true;
	}

	/// Exclusive, after all borrows and ECS writes. A false result defers all
	/// reclamation. Success may still leave live dependencies pinned.
	[[nodiscard]] bool Collect(IECSRegistry& Source)
	{
		Last = {};
		if (Registry && Registry != &Source) { return false; }
		if (!Sets.Pending && Shapes.Candidates == KMax) { return true; }
		const auto Window = Source.ReadChanges(Consumed);
		if (Window.Status != EChangeStatusType::Ready && Window.Status != EChangeStatusType::Rebuild)
		{
			return false;
		}
		for (auto* R = Readers; R; R = R->Following)
		{
			if (R->Cursor.Session && R->Cursor != Window.Upper) { return false; }
		}
		Registry = &Source;
		if (Sets.Pending)
		{
			Sync(Source, Window);
			Last.FreedSets = Sets.Drain([&](const auto& Bindings)
			{
				for (const auto& B : Bindings) { Shapes.Unpin(B.Shape.Index); }
			});
		}
		Last.FreedShapes = Shapes.Drain([](const FProxyShape&) {});
		return true;
	}

	[[nodiscard]] FProxyResourceStats ResourceStats() const noexcept
	{
		auto S = Last;
		S.LiveShapes = Shapes.Live;
		S.LiveSets = Sets.Live;
		S.ShapeSlots = Shapes.Slots.size();
		S.SetSlots = Sets.Slots.size();
		S.PendingShapes = Shapes.Pending;
		S.PendingSets = Sets.Pending;
		S.TrackingBytes = PageCount * sizeof(FPage) + Pages.capacity() * sizeof(Pages.front())
			+ Updates.capacity() * sizeof(FUpdate);
		return S;
	}

private:
	friend class FSceneCatalog;

	// A catalog's cursor advances only after its complete publication commits.
	// Intrusive registration also unwinds if the catalog constructor throws.
	struct FReader
	{
		FReader(const FProxyLibrary& Owner, const FChangeCursor& InCursor) noexcept
			: Cursor(InCursor), Previous(&Owner.Readers), Following(Owner.Readers)
		{
			if (Following) { Following->Previous = &Following; }
			*Previous = this;
		}
		~FReader()
		{
			if (Following) { Following->Previous = Previous; }
			*Previous = Following;
		}
		FReader(const FReader&) = delete;
		FReader& operator=(const FReader&) = delete;

		const FChangeCursor& Cursor;
		FReader** Previous;
		FReader* Following;
	};

	inline static std::atomic<std::uint32_t> Next{ 1 };
	inline static std::atomic<std::uint64_t> NextMesh{ 1 };

	template<class T>
	static T Issue(std::atomic<T>& Counter) noexcept
	{
		auto Value = Counter.load(std::memory_order_relaxed);
		while (Value && !Counter.compare_exchange_weak(Value, ProxyDetail::Successor(Value),
			std::memory_order_relaxed)) {}
		return Value;
	}

	static std::uint32_t Acquire() noexcept { return Issue(Next); }

	template<class T, class U>
	bool Owns(TProxyHandle<T> H, const TPool<U>& Pool) const noexcept
	{
		return H.IsValid() && H.Generation == Generation && H.Domain == Domain && H.Index < Pool.Slots.size()
			&& Pool.Slots[H.Index].Version == H.Version && Pool.Slots[H.Index].Value;
	}

	FProxyShapeHandle Store(FProxyShape Shape)
	{
		if (!Generation) { return {}; }
		if (Shape.Type == ESpatialGeometryType::Mesh)
		{
			const auto Id = Issue(NextMesh);
			if (!Id) { return {}; }
			Shape.Mesh.Id = { reinterpret_cast<std::uintptr_t>(&NextMesh), Id };
		}
		const auto I = Shapes.Add(std::move(Shape));
		if (I == KMax) { return {}; }
		auto& S = Shapes.Slots[I];
		if (S.Value->Type == ESpatialGeometryType::Mesh) { S.Value->Mesh.ContentRevision = S.Version; }
		return { Domain, Generation, I, S.Version };
	}

	// A pin prevents recycling its slot, so only store one-based slot numbers
	// after full handle validation. One cache per library, never per catalog.
	struct FUsage
	{
		std::uint32_t Generation{};
		std::array<std::uint32_t, 5> Sets{};
	};
	struct FUpdate
	{
		FEntity Entity;
		FUsage Usage;
	};
	static constexpr std::size_t KPageSize = 256;
	using FPage = std::array<FUsage, KPageSize>;

	void Prepare(std::uint32_t Index)
	{
		const auto P = Index / KPageSize;
		if (P >= Pages.size()) { Pages.resize(P + 1); }
		if (!Pages[P])
		{
			Pages[P] = std::make_unique<FPage>();
			++PageCount;
		}
	}

	void Assign(FEntity E, FUsage Current) noexcept
	{
		const auto P = E.Index / KPageSize;
		if (P >= Pages.size() || !Pages[P]) { return; }
		auto& Old = (*Pages[P])[E.Index % KPageSize];
		if (!Current.Generation && Old.Generation != E.Generation) { return; }
		for (const auto I : Current.Sets) { if (I) { ++Sets.Slots[I - 1].Pins; } }
		for (const auto I : Old.Sets) { if (I) { Sets.Unpin(I - 1); } }
		Old = Current;
	}

	std::uint32_t PinIndex(const auto* C) const noexcept
	{
		return C && Owns(C->Set, Sets) ? C->Set.Index + 1 : 0;
	}

	void Sync(IECSRegistry& Source, const FChangeWindow& Window)
	{
		if (Window.Status == EChangeStatusType::Rebuild) { RebuildPins(Source); }
		else { RefreshPins(Source, Window); }
		Consumed = Window.Upper;
	}

	void RebuildPins(IECSRegistry& Source)
	{
		Last.bRebuilt = true;
		std::vector<FEntityChunkView> Chunks;
		Source.Query().WithAny<FCollisionProxy, FTriggerProxy, FRenderProxy, FNavigationProxy, FAudioProxy>()
			.CollectChunks(Chunks);
		for (const auto& Chunk : Chunks)
		{
			for (const auto E : Chunk.GetEntities()) { Prepare(E.Index); }
		}

		// No fallible work remains. Clear old pins even if Clear() reused
		// indices or the new session contains no matching entities.
		for (const auto& Page : Pages)
		{
			if (!Page) { continue; }
			for (auto& Row : *Page)
			{
				for (const auto I : Row.Sets) { if (I) { Sets.Unpin(I - 1); } }
				Row = {};
			}
		}
		for (const auto& Chunk : Chunks)
		{
			const auto Collision = Chunk.ReadColumn<FCollisionProxy>();
			const auto Trigger = Chunk.ReadColumn<FTriggerProxy>();
			const auto Render = Chunk.ReadColumn<FRenderProxy>();
			const auto Navigation = Chunk.ReadColumn<FNavigationProxy>();
			const auto Audio = Chunk.ReadColumn<FAudioProxy>();
			Last.Rows += Chunk.Count();
			for (std::size_t I = 0; I < Chunk.Count(); ++I)
			{
				const auto E = Chunk.Entities[I];
				const auto Slot = [&](const auto& Column) { return PinIndex(Column.empty() ? nullptr : &Column[I]); };
				Assign(E, { E.Generation, { Slot(Collision), Slot(Trigger), Slot(Render), Slot(Navigation), Slot(Audio) } });
			}
		}
	}

	void RefreshPins(const IECSRegistry& Source, const FChangeWindow& Window)
	{
		Updates.clear();
		const auto Stage = [&](FEntity E)
		{
			FUsage Current;
			if (Source.IsAlive(E))
			{
				Current = { E.Generation, {
					PinIndex(Source.GetComponent<FCollisionProxy>(E)), PinIndex(Source.GetComponent<FTriggerProxy>(E)),
					PinIndex(Source.GetComponent<FRenderProxy>(E)), PinIndex(Source.GetComponent<FNavigationProxy>(E)),
					PinIndex(Source.GetComponent<FAudioProxy>(E)) } };
				if (Current.Sets != FUsage{}.Sets) { Prepare(E.Index); }
			}
			Updates.push_back({ E, Current });
		};
		for (const auto Records : { Window.First, Window.Second })
		{
			Last.Records += Records.size();
			for (const auto& R : Records)
			{
				const auto* T = R.Component;
				if ((R.Type == EEntityChangeType::ColumnIntent || R.Type == EEntityChangeType::WriteIntent)
					&& T != TypeToken<FCollisionProxy>() && T != TypeToken<FTriggerProxy>()
					&& T != TypeToken<FRenderProxy>() && T != TypeToken<FNavigationProxy>()
					&& T != TypeToken<FAudioProxy>()) { continue; }
				if (R.Type == EEntityChangeType::ColumnIntent)
				{
					for (const auto E : Source.ResolveChangedChunk(Window.Upper, R.After)) { Stage(E); }
				}
				else { Stage(R.Entity); }
			}
		}
		Last.Rows = Updates.size();
		for (const auto& U : Updates) { Assign(U.Entity, U.Usage); }
	}

	const FEntityGuid WorldId;
	const std::uintptr_t Domain = reinterpret_cast<std::uintptr_t>(&Next);
	const std::uint32_t Generation = Acquire();
	const IECSRegistry* Registry = nullptr;
	mutable FReader* Readers = nullptr;
	TPool<FProxyShape> Shapes;
	TPool<std::vector<FProxyBinding>> Sets;
	FChangeCursor Consumed{};
	std::vector<std::unique_ptr<FPage>> Pages;
	std::size_t PageCount{};
	std::vector<FUpdate> Updates;
	FProxyResourceStats Last{};
};

struct FSceneProxy
{
	FEntity Entity{};
	FEntityGuid Id{};
	std::uint32_t Part{}, Slot{};
	EProxyType Type{};
	FProxyShapeHandle Shape{};
	std::uint32_t Channels{};
	bool bEnabled{};
	FMat4 Transform{};
	FBox3d Bounds{};
	std::uint32_t QueryPart{}; ///< Dense per-Id ordinal valid for this published revision only.
};

struct FProxyStats
{
	std::size_t Records{}, Entities{}, Proxies{}, Refits{};
	bool bRebuilt{};
};

} // namespace Maho::Simulation
