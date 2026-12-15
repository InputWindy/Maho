/// @file Immutable world resources and independent fixed-width ECS declarations.
#pragma once

#include <GameWorld/SimulationGeometry.h>
#include <GameWorld/WorldObjects.h>

#include <atomic>
#include <deque>

namespace Maho::Simulation
{

enum class EProxyType : std::uint8_t { Collision, Trigger, Render, Navigation, Audio };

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
	TProxyHandle(std::uintptr_t InDomain, std::uint32_t InGeneration, std::uint32_t InIndex)
		: Domain(InDomain), Generation(InGeneration), Index(InIndex) {}

	std::uintptr_t Domain{};
	std::uint32_t Generation{};
	std::uint32_t Index{};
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

/// Append-only. Replacement creates a new version. Old versions remain
/// addressable until world teardown, including while a publication is retried.
class FProxyLibrary
{
public:
	explicit FProxyLibrary(FEntityGuid InWorld) : WorldId(InWorld) {}
	FProxyLibrary(const FProxyLibrary&) = delete;
	FProxyLibrary& operator=(const FProxyLibrary&) = delete;

	[[nodiscard]] FEntityGuid World() const noexcept { return WorldId; }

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
		// One resource key per immutable version within this world's private indices.
		Shape.Mesh = { { Generation, Shapes.size() + 1 }, 1 };
		Shape.Faces.assign(Faces.begin(), Faces.end());
		return Store(std::move(Shape));
	}

	[[nodiscard]] FProxySetHandle AddSet(std::span<const FProxyBinding> Entries)
	{
		if (!Generation || Entries.empty() || Entries.size() > KMax || Sets.size() >= KMax) { return {}; }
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
		Sets.push_back(std::move(Sorted));
		return { Domain, Generation, static_cast<std::uint32_t>(Sets.size() - 1) };
	}

	[[nodiscard]] const FProxyShape* Find(FProxyShapeHandle H) const noexcept
	{
		return Owns(H) && H.Index < Shapes.size() ? &Shapes[H.Index] : nullptr;
	}

	[[nodiscard]] std::span<const FProxyBinding> Find(FProxySetHandle H) const noexcept
	{
		if (!Owns(H) || H.Index >= Sets.size()) { return {}; }
		return Sets[H.Index];
	}

private:
	friend class FSceneCatalog;
	static constexpr auto KMax = (std::numeric_limits<std::uint32_t>::max)();
	inline static std::atomic<std::uint32_t> Next{ 1 };

	static std::uint32_t Acquire() noexcept
	{
		auto Value = Next.load(std::memory_order_relaxed);
		while (Value && !Next.compare_exchange_weak(Value, Value + 1, std::memory_order_relaxed)) {}
		return Value;
	}

	template<class T>
	bool Owns(TProxyHandle<T> H) const noexcept
	{
		return H.IsValid() && H.Generation == Generation && H.Domain == Domain;
	}

	FProxyShapeHandle Store(FProxyShape Shape)
	{
		if (!Generation || Shapes.size() >= KMax) { return {}; }
		Shapes.push_back(std::move(Shape));
		return { Domain, Generation, static_cast<std::uint32_t>(Shapes.size() - 1) };
	}

	const FEntityGuid WorldId;
	const std::uintptr_t Domain = reinterpret_cast<std::uintptr_t>(&Next);
	const std::uint32_t Generation = Acquire();
	const IECSRegistry* Registry = nullptr;
	std::deque<FProxyShape> Shapes;
	std::deque<std::vector<FProxyBinding>> Sets;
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
