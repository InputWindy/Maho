/// @file Derived spatial views of the last published ECS change window.
/// Publication is exclusive. All borrows expire on the next successful change.
#pragma once

#include <GameWorld/SceneProxyTypes.h>
#include <GameWorld/SimulationShapeQueries.h>

#include <optional>

namespace Maho::Simulation
{

class FSceneCatalog
{
	using FAffine = FSpatialIndex::FAffine;
	struct FRange
	{
		FEntity Entity;
		FSpatialKey Owner;
		std::size_t Begin{}, End{};
	};

	struct FRegion
	{
		SpatialDetail::FSpatialTree Tree;
		std::vector<std::size_t> Rows;
	};

	struct FState
	{
		std::vector<FSceneProxy> Rows; // Id, part, purpose, slot
		std::vector<FRange> Ranges;    // Full ECS identity
		std::array<FRegion, static_cast<std::size_t>(EProxyType::Audio) + 1> Regions;
		std::vector<std::size_t> RegionSlots;
		std::array<FSpatialIndex, 2> Indices;

		FBox3d Box(std::size_t I) const noexcept
		{
			return Rows[I].bEnabled ? Rows[I].Bounds : FBox3d{ { 1, 0, 0 }, {} };
		}
	};

	struct FBatch
	{
		std::vector<FSpatialShape> Shapes;
		std::vector<FSpatialInstance> Instances;
		std::vector<FSpatialKey> Unload;

		void Clear()
		{
			Shapes.clear();
			Instances.clear();
			Unload.clear();
		}
	};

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
		if (!Library.Registry) { InLibrary.Registry = &Registry; }
		(void)Backends.Register(FSpatialBackend::Cpu(KCpu));
	}
	FSceneCatalog(const FSceneCatalog&) = delete;
	FSceneCatalog& operator=(const FSceneCatalog&) = delete;

	[[nodiscard]] FEntityGuid World() const noexcept { return Library.World(); }
	[[nodiscard]] std::uint64_t Revision() const noexcept { return State.Indices[0].Revision(); }
	[[nodiscard]] FChangeCursor Cursor() const noexcept { return After; }
	[[nodiscard]] FProxyStats Stats() const noexcept { return Last; }

	/// Call after PublishChanges. Force a new baseline on external identity
	/// changes. A disabled or pending journal cannot prove a stable snapshot.
	[[nodiscard]] bool Publish(bool bForceRebuild = false)
	{
		Last = {};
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
		return true;
	}

	template<class FVisit>
	void ForEach(FEntity Entity, const FVisit& Visit) const
	{
		if (const auto* R = Lookup(Entity))
		{
			for (auto I = R->Begin; I < R->End; ++I)
			{
				const auto& P = State.Rows[I];
				if (P.bEnabled) { Visit(P); }
			}
		}
	}

	template<class FVisit>
	void ForEach(FEntityGuid Id, const FVisit& Visit) const
	{
		for (auto I = First(Id); I < State.Rows.size() && State.Rows[I].Id == Id; ++I)
		{
			const auto& P = State.Rows[I];
			if (P.bEnabled) { Visit(P); }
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
		if (!Area.IsValid() || Lane >= State.Regions.size()) { return; }
		const auto& RegionIndex = State.Regions[Lane];
		RegionIndex.Tree.Visit<false, true>(0.0, Counters,
			[&](const FBox3d& B) { return Area.Intersects(B) ? 0.0 : 1.0; },
			[&](std::size_t I)
			{
				if (Counters) { ++Counters->Candidates; }
				const auto& P = State.Rows[RegionIndex.Rows[I]];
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
		const auto Start = First(Hit.Id);
		if (Hit.Part >= State.Rows.size() - Start) { return nullptr; }
		const auto& P = State.Rows[Start + Hit.Part];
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
		const auto& Index = State.Indices[static_cast<std::size_t>(Type)];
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
	[[nodiscard]] std::size_t First(FEntityGuid Id) const noexcept
	{
		const auto It = std::lower_bound(State.Rows.begin(), State.Rows.end(), Id,
			[](const FSceneProxy& P, FEntityGuid Key) { return P.Id < Key; });
		return static_cast<std::size_t>(It - State.Rows.begin());
	}

	[[nodiscard]] const FRange* Lookup(FEntity Entity) const noexcept
	{
		const auto It = std::ranges::lower_bound(State.Ranges, EntityKey(Entity), {},
			[](const FRange& R) { return EntityKey(R.Entity); });
		return It != State.Ranges.end() && It->Entity == Entity ? &*It : nullptr;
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
			const auto Set = Library.Find(C->Set);
			if (Set.empty() || !C->Channels) { return false; }
			for (const auto& Binding : Set)
			{
				++Last.Proxies;
				Rows.push_back({ E, Owner->Id, Owner->Part, Binding.Slot, C->Type, Binding.Shape,
					C->Channels, C->bEnabled, Parent * Binding.Local.ToMatrix() });
			}
			return true;
		};
		return Append(Read<FCollisionProxy>(E)) && Append(Read<FTriggerProxy>(E))
			&& Append(Read<FRenderProxy>(E)) && Append(Read<FNavigationProxy>(E)) && Append(Read<FAudioProxy>(E));
	}

	bool Stage(FSceneProxy& P, const FSceneProxy* Old)
	{
		const auto& Shape = *Library.Find(P.Shape);
		FSpatialShape Direct;
		if (!Project(P, Shape, Direct)) { return false; }
		if (!Exact(P.Type)) { return true; }
		auto& Batch = Batches[static_cast<std::size_t>(P.Type)];
		if (!P.bEnabled)
		{
			if (!Old || Old->bEnabled) { Batch.Unload.push_back({ P.Id, P.QueryPart }); }
			if (Old) { return true; }
			// Cold construction allocates all keys, then hides inactive slots.
		}
		if (Shape.Type == ESpatialGeometryType::Mesh)
		{
			Batch.Instances.push_back({ P.Id, P.QueryPart, Shape.Mesh, P.Transform, P.Channels,
				P.Type == EProxyType::Trigger });
		}
		else
		{
			Direct.Part = P.QueryPart;
			Direct.Channels = P.Channels;
			Direct.bTrigger = P.Type == EProxyType::Trigger;
			Batch.Shapes.push_back(Direct);
		}
		return true;
	}

	bool BuildIndex(FState& Output, std::size_t Lane, std::uint64_t Next)
	{
		auto& Index = Output.Indices[Lane];
		auto& Batch = Batches[Lane];
		std::vector<FSpatialMesh> Meshes;
		if (!Batch.Instances.empty())
		{
			std::map<FEntityGuid, FSpatialMesh> Unique;
			for (const auto& Row : Output.Rows)
			{
				if (static_cast<std::size_t>(Row.Type) != Lane) { continue; }
				const auto& S = *Library.Find(Row.Shape);
				if (S.Type == ESpatialGeometryType::Mesh)
				{
					Unique.try_emplace(S.Mesh.Id, FSpatialMesh{ S.Mesh, S.Faces });
				}
			}
			for (const auto& Pair : Unique) { Meshes.push_back(Pair.second); }
		}
		const bool HasInactive = !Batch.Unload.empty();
		if (!Index.BuildScene(World(), Batch.Shapes, Meshes, Batch.Instances, Next - HasInactive))
		{
			return false;
		}
		return !HasInactive || Index.Publish(World(), Next - 1, Next, {}, {}, Batch.Unload);
	}

	bool Rebuild(std::uint64_t Next)
	{
		Last.bRebuilt = true;
		FState Output;
		std::vector<FEntityChunkView> Chunks;
		Registry.Query().WithAny<FCollisionProxy, FTriggerProxy, FRenderProxy, FNavigationProxy, FAudioProxy>()
			.CollectChunks(Chunks);
		for (const auto& Chunk : Chunks)
		{
			const auto Owners = Chunk.ReadColumn<FProxyOwner>();
			if (Owners.empty()) { return false; }
			for (std::size_t I = 0; I < Chunk.Count(); ++I)
			{
				const auto& O = Owners[I];
				Output.Ranges.push_back({ Chunk.Entities[I], { O.Id, O.Part } });
			}
		}
		std::sort(Output.Ranges.begin(), Output.Ranges.end(),
			[](const auto& A, const auto& B) { return A.Owner < B.Owner; });
		for (auto& Batch : Batches) { Batch.Clear(); }
		FSpatialKey Previous{};
		std::size_t FirstRow{};
		for (auto& R : Output.Ranges)
		{
			++Last.Entities;
			R.Begin = Output.Rows.size();
			if (Previous == R.Owner || !Expand(R.Entity, Read<FProxyOwner>(R.Entity), Output.Rows)) { return false; }
			if (Previous.Id != R.Owner.Id) { FirstRow = R.Begin; }
			Previous = R.Owner;
			R.End = Output.Rows.size();
			for (auto I = R.Begin; I < R.End; ++I)
			{
				if (I - FirstRow > (std::numeric_limits<std::uint32_t>::max)()) { return false; }
				auto& Row = Output.Rows[I];
				Row.QueryPart = static_cast<std::uint32_t>(I - FirstRow);
				if (!Stage(Row, nullptr)) { return false; }
			}
		}
		std::ranges::sort(Output.Ranges, {}, [](const FRange& R) { return EntityKey(R.Entity); });
		Output.RegionSlots.resize(Output.Rows.size());
		for (std::size_t I = 0; I < Output.Rows.size(); ++I)
		{
			auto& Lane = Output.Regions[static_cast<std::size_t>(Output.Rows[I].Type)];
			Output.RegionSlots[I] = Lane.Rows.size();
			Lane.Rows.push_back(I);
		}
		for (auto& Lane : Output.Regions)
		{
			Lane.Tree.Build(Lane.Rows.size(), [&](std::size_t I) { return Output.Box(Lane.Rows[I]); }, true);
		}
		// Reserve one private intermediate revision for initial inactive slots.
		Next = (std::max)(Next, std::uint64_t{ 2 });
		for (std::size_t I = 0; I < Batches.size(); ++I)
		{
			if (!BuildIndex(Output, I, Next)) { return false; }
			Batches[I] = {}; // cold allocations are not the sparse working set
		}
		State = std::move(Output);
		return true;
	}

	bool Update(std::uint64_t Next)
	{
		for (auto& Batch : Batches) { Batch.Clear(); }
		Changes.clear();
		for (const auto E : Dirty)
		{
			++Last.Entities;
			const auto* R = Lookup(E);
			Scratch.clear();
			if (Registry.IsAlive(E) && !Expand(E, Read<FProxyOwner>(E), Scratch)) { return false; }
			if (Scratch.size() != (R ? R->End - R->Begin : 0)) { return Rebuild(Next); }
			for (std::size_t J = 0; J < Scratch.size(); ++J)
			{
				const auto I = R->Begin + J;
				const auto& Old = State.Rows[I];
				auto& P = Scratch[J];
				if (Old.Id != P.Id || Old.Part != P.Part || Old.Type != P.Type || Old.Slot != P.Slot)
				{
					return Rebuild(Next);
				}
				if (Old.Shape == P.Shape && Old.bEnabled == P.bEnabled && Old.Channels == P.Channels
					&& std::ranges::equal(Old.Transform.M, P.Transform.M))
				{
					continue;
				}
				if (Exact(P.Type) && Old.Shape != P.Shape
					&& (Library.Find(P.Shape)->Type == ESpatialGeometryType::Mesh
						|| Library.Find(Old.Shape)->Type == ESpatialGeometryType::Mesh))
				{
					return Rebuild(Next);
				}
				P.QueryPart = Old.QueryPart;
				if (!Stage(P, &Old)) { return false; }
				Changes.emplace_back(I, P);
			}
		}
		if (Changes.empty()) { return true; }
		for (std::size_t I = 0; I < Batches.size(); ++I)
		{
			const auto& B = Batches[I];
			if (!State.Indices[I].ValidateBatch(World(), Revision(), Next, B.Shapes, B.Instances, B.Unload))
			{
				return false;
			}
		}
		// All allocations, shape tests and key checks completed. Commit under
		// the same exclusive barrier as the journal read, with no failure exits.
		for (std::size_t I = 0; I < Batches.size(); ++I)
		{
			const auto& B = Batches[I];
			State.Indices[I].ApplyBatch(Next, B.Shapes, B.Instances, B.Unload);
		}
		for (const auto& [I, P] : Changes)
		{
			const bool Refit = State.Rows[I].bEnabled || P.bEnabled;
			State.Rows[I] = P;
			if (Refit)
			{
				auto& Lane = State.Regions[static_cast<std::size_t>(P.Type)];
				Lane.Tree.Refit(State.RegionSlots[I], [&](std::size_t Ref) { return State.Box(Lane.Rows[Ref]); });
				++Last.Refits;
			}
		}
		return true;
	}

	static constexpr std::uint32_t KCpu = 1;
	const std::uintptr_t SourceDomain = reinterpret_cast<std::uintptr_t>(&FProxyLibrary::Next);
	const std::uint32_t SourceGeneration = FProxyLibrary::Acquire();
	IECSRegistry& Registry;
	const FProxyLibrary& Library;
	const FWorldObjects* Objects;
	FSpatialBackends Backends;
	FState State;
	FChangeCursor After{};
	FProxyLibrary::FReader ResourceReader{ Library, After };
	FProxyStats Last{};
	std::vector<FEntity> Dirty;
	std::vector<FSceneProxy> Scratch;
	std::vector<std::pair<std::size_t, FSceneProxy>> Changes;
	std::array<FBatch, 2> Batches;
};

} // namespace Maho::Simulation
