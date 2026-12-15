/// @file Derived spatial views of the last published ECS change window.
/// Publication is exclusive. All borrows expire on the next successful change.
#pragma once

#include <GameWorld/SceneProxyTypes.h>
#include <GameWorld/SimulationShapeQueries.h>

#include <map>
#include <memory>
#include <memory_resource>
#include <optional>
#include <stdexcept>
#include <tuple>

namespace Maho::Simulation
{

namespace ProxyDetail
{
// Both inverse checks cover either operand order of FastTwoSum (UE 5.6
// DoubleFloatOperations.ush:61-75). Equal rounded differences alone can hide a resize.
inline bool ExactTranslation(const FBox3d& Before, const FBox3d& After, FVec3d Offset) noexcept
{
	const auto Matches = [&](FVec3d A, FVec3d B)
	{
		return B - A == Offset && A + Offset == B && B - Offset == A;
	};
	return Offset.IsFinite() && Matches(Before.Min, After.Min) && Matches(Before.Max, After.Max);
}

// MSVC's default PMR resource can resolve new in the CRT. Dispatch
// through this module's aligned override to include every pool page in
// FMemory accounting, including backing storage for maps and vectors.
struct FPoolSource final : std::pmr::memory_resource
{
	std::size_t Bytes{};

	void* do_allocate(std::size_t Size, std::size_t Alignment) override
	{
		auto* Block = ::operator new(Size, std::align_val_t{ Alignment });
		Bytes += Size;
		return Block;
	}

	void do_deallocate(void* Block, std::size_t Size, std::size_t Alignment) noexcept override
	{
		Bytes -= Size;
		::operator delete(Block, std::align_val_t{ Alignment });
	}

	bool do_is_equal(const std::pmr::memory_resource& Other) const noexcept override
	{
		return this == &Other;
	}
};
} // namespace ProxyDetail

class FSceneCatalog
{
	friend class FSceneDomains3d;

	// A domain stores its own link at a stable address. Invalidate even an
	// empty domain: a new root may lie entirely outside the old search path.
	struct FDomainLink
	{
		const FSceneCatalog* Source{};
		const std::atomic_size_t* Readers{};
		std::size_t* Pending{};
		bool bStale{};

		void Invalidate() noexcept
		{
			if (!bStale) { ++*Pending; }
			bStale = true;
		}
	};
	mutable FDomainLink* DomainLink{};

	using FAffine = FSpatialIndex::FAffine;
	using FTree = SpatialDetail::FDynamicSpatialTree;
	static constexpr std::size_t KNone = static_cast<std::size_t>(-1);
	static constexpr std::size_t KLanes = static_cast<std::size_t>(EProxyType::Audio) + 1;

	struct FCooked : FSpatialIndex::FMesh
	{
		std::size_t Users{};
	};

	// Stable within a published group. A structural edit relocates only
	// that GUID's rows. Keep the projected float primitive, without a
	// second copy of the filter, identity, ordinal or transform.
	struct FSlot
	{
		FSceneProxy Row;
		std::size_t Leaf = KNone;
		FCooked* Mesh{};
		FVec3 A{}, B{}, C{};
		ESpatialShapeType Type{};

		explicit FSlot(const FSceneProxy& P) : Row(P) {}

		std::size_t Ref() noexcept { return reinterpret_cast<std::size_t>(this); }
		static FSlot& From(std::size_t Ref) noexcept { return *reinterpret_cast<FSlot*>(Ref); }
		std::size_t Lane() const noexcept { return static_cast<std::size_t>(Row.Type); }

		static FSpatialIndex::FDynamicLeaf ReadLeaf(std::size_t Ref) noexcept
		{
			const auto& S = From(Ref);
			const auto& P = S.Row;
			return { { P.Id, P.QueryPart, P.Channels, P.Type == EProxyType::Trigger, S.Type, S.A, S.B, S.C },
				S.Mesh, &P.Transform };
		}
	};

	using FOwners = std::pmr::map<FEntityGuid, std::pmr::vector<FSlot>>;
	using FEntities = std::pmr::map<std::pair<std::uint32_t, std::uint32_t>, std::span<FSlot>>;
	using FMeshes = std::pmr::map<FEntityGuid, FCooked>;

	struct FDirectory
	{
		explicit FDirectory(std::pmr::memory_resource* Pool)
			: Owners(Pool), Entities(Pool), Meshes(Pool) {}
		FOwners Owners;
		FEntities Entities;
		FMeshes Meshes;
	};

	struct FState
	{
		// One allocator for old and staged map nodes permits allocation-free
		// transfer. Only sparse directory records live in this pool. Mesh
		// faces and acceleration arrays release their own storage immediately.
		ProxyDetail::FPoolSource Source;
		// Cap geometric pool growth at one ECS chunk of single-slot
		// entries per page. Multiple rows can still share a larger block.
		std::pmr::unsynchronized_pool_resource Pool{ { KChunkBytes / sizeof(FSlot), 0 }, &Source };
		FDirectory Live{ &Pool };
		std::array<FTree, KLanes> Regions;
		std::array<FSpatialIndex, 2> Indices;
	};

	struct FPatch
	{
		std::span<FSlot> Old;
		std::size_t Begin, End;
	};

	struct FChange
	{
		FSlot* Target;
		FSlot Value;
	};

	struct FRefitPlan
	{
		std::size_t Changed{};
		std::optional<FVec3d> Offset;

		bool Include(const FSceneProxy& Before, const FSceneProxy& After) noexcept
		{
			if (Before.bEnabled != After.bEnabled) { return false; }
			if (!After.bEnabled) { return true; }
			if (!Offset) { Offset = After.Bounds.Min - Before.Bounds.Min; }
			return *Offset != FVec3d{} && ProxyDetail::ExactTranslation(Before.Bounds, After.Bounds, *Offset);
		}
	};
	using FRefits = std::array<FRefitPlan, KLanes>;

	static constexpr bool Exact(EProxyType Type) noexcept
	{
		return Type == EProxyType::Collision || Type == EProxyType::Trigger;
	}

	static constexpr auto EntityKey(FEntity E) noexcept
	{
		return std::pair{ E.Index, E.Generation };
	}

public:
	/// Registry, library and optional directory must outlive this catalog. A
	/// library belongs to one registry for its lifetime, even across Clear().
	FSceneCatalog(IECSRegistry& InRegistry, FProxyLibrary& InLibrary, const FWorldObjects* InObjects = nullptr)
		: Registry(InRegistry), Library(InLibrary), Objects(InObjects)
	{
		(void)InLibrary.TryBindRegistry(Registry); // Publish reports a registry mismatch.
		(void)Backends.Register(FSpatialBackend::Cpu(KCpu));
	}
	FSceneCatalog(const FSceneCatalog&) = delete;
	FSceneCatalog& operator=(const FSceneCatalog&) = delete;
	~FSceneCatalog()
	{
		if (DomainLink)
		{
			DomainLink->Invalidate();
			DomainLink->Source = nullptr;
		}
	}

	[[nodiscard]] FEntityGuid World() const noexcept { return Library.World(); }
	[[nodiscard]] std::uint64_t Revision() const noexcept { return State->Indices[0].Revision(); }
	/// Resident pool and tree capacity. Both exclude arrays owned by cooked meshes.
	[[nodiscard]] std::size_t PoolBytes() const noexcept { return State->Source.Bytes; }
	[[nodiscard]] std::size_t TreeBytes() const noexcept
	{
		std::size_t Bytes{};
		for (const auto& T : State->Regions) { Bytes += T.ReservedBytes(); }
		return Bytes;
	}
	/// Old plus new rows of groups merged in the last incremental window.
	[[nodiscard]] std::size_t ReorderedRows() const noexcept { return Reordered; }
	/// Leaves visited by a whole-tree refit during the latest publication, including hidden leaves.
	[[nodiscard]] std::size_t BulkRefitLeaves(EProxyType Type) const noexcept
	{
		const auto I = static_cast<std::size_t>(Type);
		return I < KLanes && Bulk[I] ? State->Regions[I].Size() : 0;
	}
	[[nodiscard]] std::size_t MeshCount() const noexcept { return State->Live.Meshes.size(); }
	[[nodiscard]] std::size_t TreeHeight(EProxyType Type) const noexcept
	{
		const auto I = static_cast<std::size_t>(Type);
		return I < KLanes ? State->Regions[I].Height() : 0;
	}
	[[nodiscard]] FChangeCursor Cursor() const noexcept { return After; }
	[[nodiscard]] FProxyStats Stats() const noexcept { return Last; }

	/// Check the same float primitives as publication without cooking meshes,
	/// allocating slots or writing ECS. Translation alone can collapse a face.
	template<class... T>
	[[nodiscard]] static bool CanProject(const FProxyLibrary& Resources, FEntityGuid Id,
		const FTransformComponent& Pose, const T*... Components)
	{
		if (!Id.IsValid()) { return false; }
		if ((!Components && ...)) { return true; }
		const auto Parent = FMat4::MakeTRS(Pose.Position, Pose.RotationEuler, Pose.Scale);
		const auto Check = [&](FSceneProxy P)
		{
			const auto* Shape = Resources.Find(P.Shape);
			FSpatialShape Direct;
			return Shape && Project(P, *Shape, Direct);
		};
		return ((!Components || VisitBindings(Resources, {}, { Id }, Parent, *Components, Check)) && ...);
	}

	/// Call after PublishChanges. Force a new baseline on external identity
	/// changes. A disabled or pending journal cannot prove a stable snapshot.
	[[nodiscard]] bool Publish(bool bForceRebuild = false) try
	{
		if (DomainLink && DomainLink->Readers->load(std::memory_order_relaxed)) { return false; }
		Last = {};
		Reordered = 0;
		Bulk = {};
		if (!SourceGeneration || Library.Registry != &Registry || !World().IsValid()) { return false; }
		const auto Window = Registry.ReadChanges(After);
		if (Window.Status != EChangeStatusType::Rebuild && Window.Status != EChangeStatusType::Ready)
		{
			return false;
		}
		Last.Records = Window.First.size() + Window.Second.size();
		const auto Next = Revision() + 1;
		if (!Next) { return false; }
		if (bForceRebuild || Window.Status == EChangeStatusType::Rebuild)
		{
			if (!Rebuild(Next)) { return false; }
		}
		else if (Last.Records)
		{
			Dirty.clear();
			Collect(Window.First, Window.Upper);
			Collect(Window.Second, Window.Upper);
			std::ranges::sort(Dirty, {}, EntityKey);
			Dirty.erase(std::unique(Dirty.begin(), Dirty.end()), Dirty.end());
			if (!Update(Next)) { return false; }
		}
		After = Window.Upper;
		if (DomainLink && Revision() == Next) { DomainLink->Invalidate(); }
		return true;
	}
	catch (const std::bad_alloc&) { return false; }
	catch (const std::length_error&) { return false; }

	template<class FVisit>
	void ForEach(FEntity Entity, const FVisit& Visit) const
	{
		for (const auto& S : Lookup(Entity))
		{
			if (S.Row.bEnabled) { Visit(S.Row); }
		}
	}

	template<class FVisit>
	void ForEach(FEntityGuid Id, const FVisit& Visit) const
	{
		const auto It = State->Live.Owners.find(Id);
		if (It == State->Live.Owners.end()) { return; }
		for (const auto& S : It->second)
		{
			if (S.Row.bEnabled) { Visit(S.Row); }
		}
	}

	template<class TOwner, class FVisit>
	void ForEach(TOwner Owner, EProxyType Type, const FVisit& Visit) const
	{
		ForEach(Owner, [&](const FSceneProxy& P) { if (P.Type == Type) { Visit(P); } });
	}

	template<class TOwner>
	[[nodiscard]] std::optional<FBox3d> Bounds(TOwner Owner, std::optional<EProxyType> Type = {}) const
	{
		std::optional<FBox3d> Result;
		ForEach(Owner, [&](const FSceneProxy& P)
		{
			if (Type && P.Type != *Type) { return; }
			if (Result) { Result->Encapsulate(P.Bounds); }
			else { Result = P.Bounds; }
		});
		return Result;
	}

	/// Closed AABB overlap only. Visit order is not a stable part of this API.
	template<class FVisit>
	void Region(EProxyType Type, const FBox3d& Area, const FVisit& Visit, FSpatialCounters* Counters = nullptr) const
	{
		const auto Lane = static_cast<std::size_t>(Type);
		if (!Area.IsValid() || Lane >= State->Regions.size()) { return; }
		const auto& RegionIndex = State->Regions[Lane];
		RegionIndex.Visit(0.0, Counters,
			[&](const FBox3d& B) { return Area.Intersects(B) ? 0.0 : 1.0; },
			[&](std::size_t I)
			{
				if (Counters) { ++Counters->Candidates; }
				const auto& P = FSlot::From(I).Row;
				if (P.bEnabled && Area.Intersects(P.Bounds)) { Visit(P); }
				return false;
			});
	}

	/// A key is local to this catalog and revision. Logical part and slot
	/// come from the returned row, never from the backend ordinal.
	[[nodiscard]] const FSceneProxy* Find(EProxyType Type, const FSpatialHit& Hit) const noexcept
	{
		if (Hit.SourceGeneration != SourceGeneration || Hit.SourceDomain != SourceDomain
			|| !Hit.bValid || !Hit.bHit || Hit.Revision != Revision() || !Exact(Type)
			|| Hit.bTrigger != (Type == EProxyType::Trigger)) { return nullptr; }
		const auto It = State->Live.Owners.find(Hit.Id);
		if (It == State->Live.Owners.end() || Hit.Part >= It->second.size()) { return nullptr; }
		const auto& P = It->second[Hit.Part].Row;
		return P.Id == Hit.Id && P.Type == Type && P.bEnabled ? &P : nullptr;
	}

	/// Resolve and execute against the same private index. No transferable
	/// plan can accidentally match another catalog at the same world revision.
	[[nodiscard]] FSpatialHit Query(EProxyType Type, FSpatialRequest Request,
		std::vector<FSpatialHit>* Out = nullptr) const
	{
		if (Out) { Out->clear(); }
		FSpatialHit Failure;
		Failure.Revision = Revision();
		if (!Exact(Type))
		{
			Failure.StatusType = ESpatialStatusType::Unsupported;
			return Failure;
		}
		if (!Revision()) { return Failure; }
		const auto& Index = State->Indices[static_cast<std::size_t>(Type)];
		FSpatialPlan Plan;
		if (!Backends.Resolve(KCpu, Index, Request.OperationType, ESpatialPrecisionType::Exact, 1, Plan))
		{
			Failure.StatusType = ESpatialStatusType::Unsupported;
			return Failure;
		}
		Request.Query.bIncludeTriggers = Type == EProxyType::Trigger;
		auto Result = Plan.Execute(Index, Request, Out);
		const auto Stamp = [&](FSpatialHit& Hit)
		{
			Hit.SourceGeneration = SourceGeneration;
			Hit.SourceDomain = SourceDomain;
		};
		Stamp(Result);
		if (Out) { for (auto& Hit : *Out) { Stamp(Hit); } }
		return Result;
	}

private:
	[[nodiscard]] std::span<FSlot> Lookup(FEntity E) const noexcept
	{
		const auto It = State->Live.Entities.find(EntityKey(E));
		return It == State->Live.Entities.end() ? std::span<FSlot>{} : It->second;
	}

	void Collect(std::span<const FEntityChange> Records, FChangeCursor Upper)
	{
		for (const auto& Change : Records)
		{
			const auto* T = Change.Component;
			if ((Change.Type == EEntityChangeType::ColumnIntent || Change.Type == EEntityChangeType::WriteIntent)
				&& T != TypeToken<FTransformComponent>() && T != TypeToken<FProxyOwner>()
				&& T != TypeToken<FCollisionProxy>() && T != TypeToken<FTriggerProxy>()
				&& T != TypeToken<FRenderProxy>() && T != TypeToken<FNavigationProxy>()
				&& T != TypeToken<FAudioProxy>())
			{
				continue;
			}
			if (Change.Type == EEntityChangeType::ColumnIntent)
			{
				const auto Members = Registry.ResolveChangedChunk(Upper, Change.After);
				Dirty.insert(Dirty.end(), Members.begin(), Members.end());
			}
			else
			{
				Dirty.push_back(Change.Entity); // includes destruction and old generations
			}
		}
	}

	template<CComponent T>
	[[nodiscard]] const T* Read(FEntity E) const noexcept
	{
		return std::as_const(Registry).GetComponent<T>(E);
	}

	// A box remains an exact direct primitive only if every output axis
	// depends on one input axis. The affine validity check excludes rank loss.
	static bool AxisAligned(const FMat4& M) noexcept
	{
		for (int I = 0; I < 3; ++I)
		{
			if ((M.At(0,I) != 0) + (M.At(1,I) != 0) + (M.At(2,I) != 0) != 1) { return false; }
		}
		return true;
	}

	// Project to the actual float primitives consumed by FSpatialIndex.
	// Use the same affine evaluation as its instanced mesh path.
	static bool Project(FSceneProxy& P, const FProxyShape& S, FSpatialShape& Direct)
	{
		const FAffine Affine{ P.Transform };
		if (!Affine.Usable(S.Bounds)) { return false; }
		P.Bounds = Affine.Transform(S.Bounds);
		if (S.Type == ESpatialGeometryType::Mesh) { return true; }
		if (S.Type == ESpatialGeometryType::Triangle)
		{
			const auto Point = [&](FVec3 V) { return Affine.Point(FVec3d::FromFloat(V)).ToFloat(); };
			Direct = FSpatialShape::Triangle(P.Id, Point(S.Triangle.A), Point(S.Triangle.B), Point(S.Triangle.C));
		}
		else if (S.Type == ESpatialGeometryType::Box)
		{
			if (!Exact(P.Type)) { return true; }
			if (!AxisAligned(P.Transform)) { return false; }
			Direct = FSpatialShape::Box(P.Id, P.Bounds.Min.ToFloat(), P.Bounds.Max.ToFloat());
		}
		else { return false; }
		if (!SpatialDetail::Usable(Direct)) { return false; }
		P.Bounds = SpatialDetail::Bounds(Direct);
		return true;
	}

	static bool VisitBindings(const FProxyLibrary& Resources, FEntity E, const FProxyOwner& Owner,
		const FMat4& Parent, const auto& C, const auto& Visit)
	{
		const auto Set = Resources.Find(C.Set);
		if (Set.empty() || !C.Channels) { return false; }
		for (const auto& B : Set)
		{
			if (!Visit(FSceneProxy{ E, Owner.Id, Owner.Part, B.Slot, C.Type, B.Shape,
				C.Channels, C.bEnabled, Parent * B.Local.ToMatrix() })) { return false; }
		}
		return true;
	}

	bool Expand(FEntity E, const FProxyOwner* Owner, std::vector<FSceneProxy>& Rows)
	{
		const auto* Transform = Read<FTransformComponent>(E);
		FMat4 Parent;
		const auto Start = Rows.size();
		const auto Append = [&](const auto* C)
		{
			if (!C) { return true; }
			if (Rows.size() == Start)
			{
				if (!Owner || !Owner->Id.IsValid() || !Transform || (Objects && !Owner->Matches(*Objects, E)))
				{
					return false;
				}
				Parent = FMat4::MakeTRS(Transform->Position, Transform->RotationEuler, Transform->Scale);
			}
			return VisitBindings(Library, E, *Owner, Parent, *C, [&](const FSceneProxy& P)
			{
				++Last.Proxies;
				Rows.push_back(P);
				return true;
			});
		};
		return Append(Read<FCollisionProxy>(E)) && Append(Read<FTriggerProxy>(E))
			&& Append(Read<FRenderProxy>(E)) && Append(Read<FNavigationProxy>(E)) && Append(Read<FAudioProxy>(E));
	}

	static auto Key(const FSceneProxy& P) noexcept
	{
		return std::tuple{ P.Part, P.Type, P.Slot };
	}

	static bool Same(const FSceneProxy& A, const FSceneProxy& B) noexcept
	{
		return A.Entity == B.Entity && A.Shape == B.Shape && A.bEnabled == B.bEnabled
			&& A.Channels == B.Channels && std::ranges::equal(A.Transform.M, B.Transform.M);
	}

	static FBox3d Box(const FSlot& S) noexcept
	{
		return S.Row.bEnabled ? S.Row.Bounds : FBox3d{ { 1, 0, 0 }, {} };
	}

	// A library gives each immutable mesh version a distinct resource id.
	// Cook once across both exact lanes, never for a disabled or broad-only row.
	bool ProjectSlot(FSlot& S, FMeshes& Live, FMeshes& Added)
	{
		auto& P = S.Row;
		const auto* Shape = Library.Find(P.Shape);
		FSpatialShape Direct;
		if (!Shape || !Project(P, *Shape, Direct)) { return false; }
		if (!Exact(P.Type) || !P.bEnabled) { return true; }
		S.Type = Direct.Type;
		S.A = Direct.A;
		S.B = Direct.B;
		S.C = Direct.C;
		if (Shape->Type == ESpatialGeometryType::Mesh)
		{
			const auto Id = Shape->Mesh.Id;
			const auto I = Live.find(Id);
			if (I != Live.end()) { S.Mesh = &I->second; }
			else
			{
				auto [J, New] = Added.try_emplace(Id);
				if (New && !J->second.Cook({ Shape->Mesh, Shape->Faces })) { return false; }
				S.Mesh = &J->second;
			}
			if (S.Mesh->Key != Shape->Mesh) { return false; }
		}
		return true;
	}

	static void Acquire(FState& Output, FSlot& S) noexcept
	{
		if (!S.Row.bEnabled || !Exact(S.Row.Type)) { return; }
		if (S.Mesh) { ++S.Mesh->Users; }
		++Output.Indices[S.Lane()].CountOf(S.Type, S.Mesh);
	}

	void Release(const FSlot& S) noexcept
	{
		if (!S.Row.bEnabled || !Exact(S.Row.Type)) { return; }
		--State->Indices[S.Lane()].CountOf(S.Type, S.Mesh);
		if (S.Mesh && --S.Mesh->Users == 0)
		{
			const auto Id = S.Mesh->Key.Id;
			State->Live.Meshes.erase(Id);
		}
	}

	// Merge previous and next sorted rows. An unchanged binding can keep
	// its leaf even if another part shifted the dense query ordinal.
	bool PrepareGroup(FDirectory& Dest, FMeshes& Live, std::span<FSlot> Rows, std::span<FSlot> Old)
	{
		if (!Rows.empty() && Rows.size() - 1 > (std::numeric_limits<std::uint32_t>::max)()) { return false; }
		std::ranges::sort(Rows, {}, [](const FSlot& S) { return Key(S.Row); });
		for (std::size_t I = 0; I < Rows.size();)
		{
			const auto Begin = I;
			const auto& First = Rows[I].Row;
			do
			{
				auto& S = Rows[I];
				auto& P = S.Row;
				if (P.Entity != First.Entity) { return false; }
				const auto Ordinal = static_cast<std::uint32_t>(I);
				while (!Old.empty() && Key(Old.front().Row) < Key(P))
				{
					Drops.push_back(&Old.front());
					Old = Old.subspan(1);
				}
				if (!Old.empty() && Key(Old.front().Row) == Key(P) && Same(Old.front().Row, P))
				{
					S = Old.front();
					Old = Old.subspan(1);
				}
				else if (!ProjectSlot(S, Live, Dest.Meshes)) { return false; }
				P.QueryPart = Ordinal;
				++I;
			}
			while (I < Rows.size() && Rows[I].Row.Part == First.Part);
			if (!Dest.Entities.try_emplace(EntityKey(First.Entity), Rows.subspan(Begin, I - Begin)).second)
			{
				return false;
			}
		}
		for (auto& S : Old) { Drops.push_back(&S); }
		return true;
	}

	void Stamp(FState& Output, std::uint64_t Next) const noexcept
	{
		for (std::size_t I = 0; I < Output.Indices.size(); ++I)
		{
			auto& Index = Output.Indices[I];
			Index.Dynamic = &Output.Regions[I];
			Index.ReadLeaf = FSlot::ReadLeaf;
			Index.WorldId = World();
			Index.Version = Next;
		}
	}

	bool Rebuild(std::uint64_t Next)
	{
		Last.bRebuilt = true;
		auto Output = std::make_unique<FState>();
		auto& Dest = Output->Live;
		std::vector<FEntityChunkView> Chunks;
		Registry.Query().WithAny<FCollisionProxy, FTriggerProxy, FRenderProxy, FNavigationProxy, FAudioProxy>()
			.CollectChunks(Chunks);
		for (const auto& Chunk : Chunks)
		{
			const auto Owners = Chunk.ReadColumn<FProxyOwner>();
			if (Owners.empty()) { return false; }
			for (std::size_t I = 0; I < Chunk.Count(); ++I)
			{
				++Last.Entities;
				Scratch.clear();
				if (!Expand(Chunk.Entities[I], &Owners[I], Scratch)) { return false; }
				auto& Rows = Dest.Owners[Owners[I].Id];
				for (const auto& P : Scratch) { Rows.emplace_back(P); }
			}
		}
		std::array<std::vector<std::size_t>, KLanes> Refs;
		for (auto& [Id, Rows] : Dest.Owners)
		{
			if (!PrepareGroup(Dest, Dest.Meshes, Rows, {})) { return false; }
			for (auto& S : Rows)
			{
				Acquire(*Output, S);
				Refs[S.Lane()].push_back(S.Ref());
			}
		}
		for (std::size_t I = 0; I < KLanes; ++I)
		{
			if (!Output->Regions[I].Build(Refs[I], [](std::size_t Ref) { return Box(FSlot::From(Ref)); },
				[](std::size_t Ref, std::size_t Leaf) { FSlot::From(Ref).Leaf = Leaf; })) { return false; }
		}
		Stamp(*Output, Next);
		State.swap(Output);
		return true;
	}

	// Classify the entire window before merging. Both sides of a move, a
	// same-slot generation change and a swap of owners must be visible here.
	bool Gather(FOwners& Affected)
	{
		Scratch.clear();
		Patches.clear();
		for (const auto E : Dirty)
		{
			++Last.Entities;
			const auto Old = Lookup(E);
			const auto Begin = Scratch.size();
			if (Registry.IsAlive(E) && !Expand(E, Read<FProxyOwner>(E), Scratch)) { return false; }
			const auto Rows = std::span(Scratch).subspan(Begin);
			if (Old.empty() && Rows.empty()) { continue; }
			Patches.push_back({ Old, Begin, Scratch.size() });
			if (Old.size() != Rows.size() || Old.front().Row.Id != Rows.front().Id
				|| !std::ranges::equal(Old, Rows, {}, [](const FSlot& S) { return Key(S.Row); }, Key))
			{
				if (!Old.empty()) { Affected.try_emplace(Old.front().Row.Id); }
				if (!Rows.empty()) { Affected.try_emplace(Rows.front().Id); }
			}
		}
		return true;
	}

	bool Prepare(FDirectory& Pending, FRefits& Refits)
	{
		Changes.clear();
		Drops.clear();
		if (!Gather(Pending.Owners)) { return false; }
		auto& Live = State->Live;
		for (const auto& Patch : Patches)
		{
			if (Patch.Begin == Patch.End) { continue; }
			const auto It = Pending.Owners.find(Scratch[Patch.Begin].Id);
			for (auto I = Patch.Begin; I < Patch.End; ++I)
			{
				auto& P = Scratch[I];
				if (It != Pending.Owners.end())
				{
					It->second.emplace_back(P);
					continue;
				}
				auto& Old = Patch.Old[I - Patch.Begin];
				if (Same(Old.Row, P)) { continue; }
				P.QueryPart = Old.Row.QueryPart;
				auto& C = Changes.emplace_back(&Old, FSlot(P));
				if (!ProjectSlot(C.Value, Live.Meshes, Pending.Meshes)) { return false; }
				++Refits[Old.Lane()].Changed;
			}
		}
		if (Pending.Owners.empty()) { return true; }
		std::array<std::size_t, KLanes> Target{};
		for (std::size_t I = 0; I < KLanes; ++I) { Target[I] = State->Regions[I].Size(); }
		for (auto& [Id, Rows] : Pending.Owners)
		{
			std::span<FSlot> Old;
			const auto It = Live.Owners.find(Id);
			if (It != Live.Owners.end()) { Old = It->second; }
			for (const auto& S : Old)
			{
				--Target[S.Lane()];
				if (!std::ranges::binary_search(Dirty, EntityKey(S.Row.Entity), {}, EntityKey))
				{
					Rows.emplace_back(S.Row);
				}
			}
			Reordered += Old.size() + Rows.size();
			if (!PrepareGroup(Pending, Live.Meshes, Rows, Old)) { return false; }
			for (const auto& S : Rows) { ++Target[S.Lane()]; }
		}
		for (std::size_t I = 0; I < KLanes; ++I)
		{
			if (!State->Regions[I].Reserve(Target[I])) { return false; }
		}
		return true;
	}

	// No allocations, validation or failure exits beyond this point. Keep all
	// old groups alive until their last leaf reference has been redirected.
	void Commit(FDirectory& Pending, std::uint64_t Next, FRefits& Refits) noexcept
	{
		auto& Live = State->Live;
		if (!Pending.Meshes.empty()) { Live.Meshes.merge(Pending.Meshes); }
		for (auto& [Id, Rows] : Pending.Owners)
		{
			for (auto& S : Rows)
			{
				if (S.Leaf == KNone) { Acquire(*State, S); }
				else
				{
					State->Regions[S.Lane()].SetRef(S.Leaf, S.Ref());
				}
			}
		}
		// Dirty entities are unique. Without regrouping, each stable key maps to exactly
		// one old leaf. Only fully covered lanes need projection comparisons.
		for (std::size_t I = 0; I < KLanes; ++I)
		{
			const auto Count = Refits[I].Changed;
			Bulk[I] = Pending.Owners.empty() && Count > 1 && Count == State->Regions[I].Size();
		}
		for (auto& C : Changes)
		{
			Acquire(*State, C.Value);
			const auto I = C.Value.Lane();
			if (Bulk[I]) { Bulk[I] = Refits[I].Include(C.Target->Row, C.Value.Row); }
		}
		for (const auto* S : Drops)
		{
			State->Regions[S->Lane()].Remove(S->Leaf);
			Release(*S);
		}
		for (auto& [Target, S] : Changes)
		{
			const bool Refit = Target->Row.bEnabled || S.Row.bEnabled;
			Release(*Target);
			S.Leaf = Target->Leaf;
			*Target = S;
			if (Refit)
			{
				if (!Bulk[S.Lane()]) { State->Regions[S.Lane()].Refit(S.Leaf, Box(S)); }
				++Last.Refits;
			}
		}
		for (std::size_t I = 0; I < KLanes; ++I)
		{
			if (Bulk[I] && Refits[I].Offset)
			{
				State->Regions[I].RefitAll([](std::size_t Ref) noexcept { return Box(FSlot::From(Ref)); });
			}
			else { Bulk[I] = false; }
		}
		for (auto& [Id, Rows] : Pending.Owners)
		{
			const auto It = Live.Owners.find(Id);
			if (It != Live.Owners.end())
			{
				for (const auto& S : It->second) { Live.Entities.erase(EntityKey(S.Row.Entity)); }
				Live.Owners.erase(It);
			}
			for (auto& S : Rows)
			{
				if (S.Leaf == KNone) { S.Leaf = State->Regions[S.Lane()].Insert(S.Ref(), Box(S)); }
			}
		}
		if (!Pending.Owners.empty())
		{
			std::erase_if(Pending.Owners, [](const auto& Entry) { return Entry.second.empty(); });
			Live.Owners.merge(Pending.Owners);
			Live.Entities.merge(Pending.Entities);
		}
		Stamp(*State, Next);
	}

	bool Update(std::uint64_t Next)
	{
		FDirectory Pending(&State->Pool);
		FRefits Refits{};
		if (!Prepare(Pending, Refits)) { return false; }
		if (!Changes.empty() || !Pending.Owners.empty()) { Commit(Pending, Next, Refits); }
		return true;
	}

	static constexpr std::uint32_t KCpu = 1;
	const std::uintptr_t SourceDomain = reinterpret_cast<std::uintptr_t>(&FProxyLibrary::Next);
	const std::uint32_t SourceGeneration = FProxyLibrary::Acquire();
	IECSRegistry& Registry;
	const FProxyLibrary& Library;
	const FWorldObjects* Objects;
	FSpatialBackends Backends;
	std::unique_ptr<FState> State = std::make_unique<FState>();
	FChangeCursor After{};
	FProxyLibrary::FReader ResourceReader{ Library, After };
	FProxyStats Last{};
	std::array<bool, KLanes> Bulk{};
	std::size_t Reordered{};
	std::vector<FEntity> Dirty;
	std::vector<FSceneProxy> Scratch;
	std::vector<FPatch> Patches;
	std::vector<FChange> Changes;
	std::vector<FSlot*> Drops;
};

} // namespace Maho::Simulation
