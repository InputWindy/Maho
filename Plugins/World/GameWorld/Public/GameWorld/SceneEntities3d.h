/// @file Exclusive scene materialization. See docs/ME04_SCENE_ENTITIES.md.
#pragma once

#include <GameWorld/SceneProxy.h>
#include <GameWorld/WorldStreamTypes.h>

#include <array>
#include <bit>
#include <map>
#include <optional>
#include <stdexcept>
#include <tuple>
#include <unordered_map>

namespace Maho::Simulation
{

struct FSceneSpawn3d
{
	FEntityGuid Id{};
	std::uint32_t Part{};
	FVec3d Position{}; // Absolute.
	FVec3 RotationEuler{};
	FVec3 Scale{ 1, 1, 1 };
	std::optional<FCollisionProxy> Collision;
	std::optional<FTriggerProxy> Trigger;
	std::optional<FRenderProxy> Render;
	std::optional<FNavigationProxy> Navigation;
	std::optional<FAudioProxy> Audio;
	FStreamTicket3d Source{}; // Empty for local parts, otherwise the incoming ticket.
};

struct FSceneEdit3d
{
	FEntity Entity{};
	std::optional<FVec3d> Position; // Absolute, or destroy this generation.
};

/// Owns the identity and structure of managed rows for one registry lifetime.
/// Only the driver may change lifetime, owner or pose membership. Systems
/// can write the relative pose and maintain their own proxy components.
/// Neither ECS nor catalog publication occurs here.
class FSceneEntities3d
{
	struct FKey
	{
		FEntityGuid Id;
		std::uint32_t Part;
		bool operator==(const FKey&) const noexcept = default;
	};
	struct FHash
	{
		std::size_t operator()(const FKey& K) const noexcept
		{
			return static_cast<std::size_t>(K.Id.Hash() ^ (K.Part * 0x9e3779b97f4a7c15ull));
		}
	};
	struct FLess
	{
		bool operator()(FWorldCell3d A, FWorldCell3d B) const noexcept
		{
			return std::tie(A.X, A.Y, A.Z) < std::tie(B.X, B.Y, B.Z);
		}
	};

	// Hash nodes stay put across rehashes. Both dense arrays repair only the
	// displaced tail's index on removal. No ECS column address survives a create.
	struct FSlot
	{
		// Both arrays contain at most one entry per live 32-bit ECS slot.
		std::uint32_t Row{}, Member{};
		bool Adding{};
	};
	using FDirectory = std::pmr::unordered_map<FKey, FSlot, FHash>;
	using FEntry = FDirectory::value_type;
	struct FCell
	{
		FStreamTicket3d Ticket{};
		std::vector<FEntry*> Members;
		const FStreamChange3d* Pending{};
		std::size_t Incoming{};
	};
	struct FRow
	{
		FVec3d Absolute;
		FEntity Entity;
		FEntry* Entry;
		FCell* Cell;
		bool Moving{}, Dropping{};
	};
	struct FMove
	{
		std::size_t Index;
		FVec3d Absolute;
		FVec3 Relative;
	};
	struct FAdd
	{
		FEntry* Entry;
		FCell* Cell;
		FVec3 Relative;
		bool Fresh;
		FEntity Entity{};
	};

public:
	explicit FSceneEntities3d(IECSRegistry& InRegistry, FProxyLibrary& InLibrary,
		FWorldOriginState Initial = {}) : Registry(InRegistry), Library(InLibrary), State(Initial)
	{
		// Type interning is an initialization-only, noexcept Core operation.
		// Register layouts before the first fallible structural transaction.
		if (!Registry.RegisterComponent<FProxyOwner>() || !Registry.RegisterComponent<FTransformComponent>()
			|| !Registry.RegisterComponent<FCollisionProxy>() || !Registry.RegisterComponent<FTriggerProxy>()
			|| !Registry.RegisterComponent<FRenderProxy>() || !Registry.RegisterComponent<FNavigationProxy>()
			|| !Registry.RegisterComponent<FAudioProxy>())
		{
			throw std::invalid_argument("Conflicting scene component layout");
		}
		if (!Library.TryBindRegistry(Registry))
		{
			throw std::invalid_argument("Scene proxy library belongs to another registry");
		}
	}
	FSceneEntities3d(const FSceneEntities3d&) = delete;
	FSceneEntities3d& operator=(const FSceneEntities3d&) = delete;

	[[nodiscard]] bool IsBoundTo(const IECSRegistry& Candidate) const noexcept { return &Registry == &Candidate; }
	[[nodiscard]] const FWorldOriginState& Origin() const noexcept { return State; }
	[[nodiscard]] std::size_t Size() const noexcept { return Rows.size(); }

	[[nodiscard]] FEntity Find(FEntityGuid Id, std::uint32_t Part = 0) const
	{
		const auto It = Directory.find({ Id, Part });
		if (It == Directory.end()) { return {}; }
		const auto Entity = Rows[It->second.Row].Entity;
		return Registry.IsAlive(Entity) ? Entity : FEntity{};
	}

	/// False leaves live members and origin intact. A refused creation can
	/// consume generations and journal space for the discarded entities.
	[[nodiscard]] bool Apply(std::span<const FSceneSpawn3d> Spawns, std::span<const FSceneEdit3d> Edits,
		std::span<const FStreamChange3d> Changes, std::optional<FVec3d> NewOrigin)
	{
		auto Target = State;
		if (!Library.World().IsValid() || !Target.Origin.IsFinite()) { return false; }
		if (NewOrigin && *NewOrigin != State.Origin)
		{
			if (!NewOrigin->IsFinite() || Target.RebaseCount == (std::numeric_limits<std::uint64_t>::max)())
			{
				return false;
			}
			Target.Origin = *NewOrigin;
			++Target.RebaseCount;
		}
		if (Spawns.empty() && Edits.empty() && Changes.empty() && State.Origin == Target.Origin) { return true; }

		Moves.clear();
		Drops.clear();
		Adds.clear();
		PendingCells.clear();
		bool Ready{};
		try
		{
			Ready = Stage(Spawns, Edits, Changes, Target);
			if (Ready)
			{
				for (std::size_t I = 0; I < Adds.size(); ++I)
				{
					Adds[I].Entity = Create(Spawns[I], Adds[I].Relative);
					if (!Adds[I].Entity.IsValid()) { Ready = false; break; }
				}
			}
		}
		catch (...)
		{
			Discard();
			throw;
		}
		if (!Ready) { Discard(); return false; }
		Commit(Spawns);
		State = Target;
		return true;
	}

private:
	const FTransformComponent* Pose(const FRow& Row) const
	{
		const auto& R = std::as_const(Registry);
		const auto* Owner = R.GetComponent<FProxyOwner>(Row.Entity);
		const auto& Key = Row.Entry->first;
		return Owner && Owner->Id == Key.Id && Owner->Part == Key.Part
			? R.GetComponent<FTransformComponent>(Row.Entity) : nullptr;
	}

	bool StageCell(const FStreamChange3d& Change)
	{
		const auto& After = Change.After;
		if (Change.Before == After || (After != FStreamTicket3d{} && (After.World != Library.World()
			|| After.Key != Change.Key || !After.Request || !After.Registration || !After.Version))) { return false; }

		auto& Cell = Cells[Change.Key];
		if (Cell.Pending) { return false; }
		PendingCells.push_back(&Cell);
		Cell.Pending = &Change;
		if (Change.Before != Cell.Ticket) { return false; }
		for (auto* Entry : Cell.Members)
		{
			auto& Row = Rows[Entry->second.Row];
			if (!Pose(Row)) { return false; }
			Drops.push_back(Entry);
			Row.Dropping = true;
		}
		return true;
	}

	bool StageEdit(const FSceneEdit3d& Edit, const FWorldOriginState& Target)
	{
		const auto& R = std::as_const(Registry);
		const auto* Owner = R.GetComponent<FProxyOwner>(Edit.Entity);
		const auto* Transform = R.GetComponent<FTransformComponent>(Edit.Entity);
		if (!Owner || !Transform) { return false; }
		const auto It = Directory.find({ Owner->Id, Owner->Part });
		if (It == Directory.end()) { return false; }
		const auto Index = It->second.Row;
		auto& Row = Rows[Index];
		if (Row.Entity != Edit.Entity || Row.Dropping || Row.Moving) { return false; }
		if (!Edit.Position)
		{
			Drops.push_back(&*It);
			Row.Dropping = true;
			return true;
		}
		return StageMove(Index, *Edit.Position, Target, *Transform);
	}

	bool StageMove(std::size_t Index, FVec3d Absolute, const FWorldOriginState& Target,
		const FTransformComponent& PoseValue)
	{
		FVec3 Relative;
		if (!TryWorldRelative(Target, Absolute, Relative)) { return false; }
		const auto& Row = Rows[Index];
		const auto& R = std::as_const(Registry);
		if (!FSceneCatalog::CanProject(Library, Row.Entry->first.Id,
			{ Relative, PoseValue.RotationEuler, PoseValue.Scale }, R.GetComponent<FCollisionProxy>(Row.Entity),
			R.GetComponent<FTriggerProxy>(Row.Entity), R.GetComponent<FRenderProxy>(Row.Entity),
			R.GetComponent<FNavigationProxy>(Row.Entity), R.GetComponent<FAudioProxy>(Row.Entity)))
		{
			return false;
		}
		Moves.push_back({ Index, Absolute, Relative });
		Rows[Index].Moving = true;
		return true;
	}

	bool Rebase(std::size_t Index, const FWorldOriginState& Target)
	{
		const auto& Row = Rows[Index];
		if (Row.Moving || Row.Dropping) { return true; }
		const auto* Transform = Pose(Row);
		if (!Transform) { return false; }
		// Only axes changed by a system lose their original sub-float residual.
		const auto Old = State.ToRelativeFloat(Row.Absolute);
		const auto Now = Transform->Position;
		auto Point = Row.Absolute;
		if (Now.X != Old.X || Now.Y != Old.Y || Now.Z != Old.Z)
		{
			FVec3d Current;
			if (!TryWorldAbsolute(State, Now, Current)) { return false; }
			if (Now.X != Old.X) { Point.X = Current.X; }
			if (Now.Y != Old.Y) { Point.Y = Current.Y; }
			if (Now.Z != Old.Z) { Point.Z = Current.Z; }
		}
		return StageMove(Index, Point, Target, *Transform);
	}

	bool StageAdd(const FSceneSpawn3d& S, const FWorldOriginState& Target)
	{
		const auto Ptr = [](const auto& C) { return C ? &*C : nullptr; };
		FVec3 Relative;
		if (!S.Id.IsValid() || !TryWorldRelative(Target, S.Position, Relative)
			|| !FVec3d::FromFloat(S.RotationEuler).IsFinite() || !FVec3d::FromFloat(S.Scale).IsFinite()
			|| !S.Scale.X || !S.Scale.Y || !S.Scale.Z) { return false; }
		if (!FSceneCatalog::CanProject(Library, S.Id, { Relative, S.RotationEuler, S.Scale },
			Ptr(S.Collision), Ptr(S.Trigger), Ptr(S.Render), Ptr(S.Navigation), Ptr(S.Audio))) { return false; }

		FCell* Source{};
		if (S.Source != FStreamTicket3d{})
		{
			const auto It = Cells.find(S.Source.Key);
			if (It == Cells.end() || !It->second.Pending || It->second.Pending->After != S.Source) { return false; }
			Source = &It->second;
			++Source->Incoming;
		}
		const auto [It, Fresh] = Directory.try_emplace({ S.Id, S.Part });
		if (!Fresh && (It->second.Adding || !Rows[It->second.Row].Dropping)) { return false; }
		Adds.push_back({ &*It, Source, Relative, Fresh });
		It->second.Adding = true;
		return true;
	}

	bool Stage(std::span<const FSceneSpawn3d> Spawns, std::span<const FSceneEdit3d> Edits,
		std::span<const FStreamChange3d> Changes, const FWorldOriginState& Target)
	{
		// Reserve undo records before inserting placeholders.
		PendingCells.reserve(Changes.size());
		Adds.reserve(Spawns.size());
		for (const auto& C : Changes) { if (!StageCell(C)) { return false; } }
		for (const auto& E : Edits) { if (!StageEdit(E, Target)) { return false; } }
		if (Target.Origin != State.Origin)
		{
			Moves.reserve(Rows.size() - Drops.size());
			for (std::size_t I = 0; I < Rows.size(); ++I) { if (!Rebase(I, Target)) { return false; } }
		}
		if (Directory.empty() && !Spawns.empty()) { Directory.reserve(Spawns.size()); }
		for (const auto& S : Spawns) { if (!StageAdd(S, Target)) { return false; } }
		const auto Need = Rows.size() - Drops.size() + Adds.size();
		if (Need > Rows.capacity()) { Rows.reserve((std::max)(Need, Rows.capacity() + Rows.capacity() / 2)); }
		for (auto* Cell : PendingCells) { Cell->Members.reserve(Cell->Incoming); }
		return true;
	}

	FEntity Create(const FSceneSpawn3d& S, FVec3 Relative)
	{
		// Build the final signature once. No transient archetype or migration.
		std::array<FComponentTypeDesc, 7> Types;
		std::array<const void*, 7> Data;
		std::size_t Count{};
		const auto Add = [&]<class T>(const T& Value)
		{
			Types[Count] = MakeComponentDesc<T>();
			Data[Count++] = &Value;
		};
		const FProxyOwner Owner{ S.Id, S.Part };
		const FTransformComponent PoseValue{ Relative, S.RotationEuler, S.Scale };
		Add(Owner);
		Add(PoseValue);
		if (S.Collision) { Add(*S.Collision); }
		if (S.Trigger) { Add(*S.Trigger); }
		if (S.Render) { Add(*S.Render); }
		if (S.Navigation) { Add(*S.Navigation); }
		if (S.Audio) { Add(*S.Audio); }
		return Registry.CreateEntityRaw({ Types.data(), Count }, { Data.data(), Count });
	}

	void Destroy(FEntity Entity)
	{
		if (!Registry.DestroyEntity(Entity)) { throw std::logic_error("Scene lost exclusive ECS ownership"); }
	}

	void Discard()
	{
		for (auto It = Adds.rbegin(); It != Adds.rend(); ++It)
		{
			if (It->Entity.IsValid()) { Destroy(It->Entity); }
			if (It->Fresh) { Directory.erase(It->Entry->first); }
			else { It->Entry->second.Adding = false; }
		}
		for (auto* E : Drops) { Rows[E->second.Row].Dropping = false; }
		for (const auto& M : Moves) { Rows[M.Index].Moving = false; }
		for (auto* Cell : PendingCells)
		{
			const auto Key = Cell->Pending->Key;
			Cell->Pending = nullptr;
			Cell->Incoming = 0;
			if (!Cell->Ticket.Request) { Cells.erase(Key); }
		}
	}

	void Drop(FEntry& Entry)
	{
		const auto& Slot = Entry.second;
		auto& Row = Rows[Slot.Row];
		Destroy(Row.Entity);
		if (Row.Cell)
		{
			auto& Members = Row.Cell->Members;
			Members[Slot.Member] = Members.back();
			Members[Slot.Member]->second.Member = Slot.Member;
			Members.pop_back();
		}
		Row = Rows.back();
		Row.Entry->second.Row = Slot.Row;
		Rows.pop_back();
		if (!Slot.Adding) { Directory.erase(Entry.first); }
	}

	void Commit(std::span<const FSceneSpawn3d> Spawns)
	{
		for (const auto& M : Moves)
		{
			auto& Row = Rows[M.Index];
			Registry.GetComponent<FTransformComponent>(Row.Entity)->Position = M.Relative;
			Row.Absolute = M.Absolute;
			Row.Moving = false;
		}
		for (auto* E : Drops) { Drop(*E); }
		for (auto* Cell : PendingCells)
		{
			const auto& Change = *Cell->Pending;
			Cell->Ticket = Change.After;
			Cell->Pending = nullptr;
			Cell->Incoming = 0;
			if (!Cell->Ticket.Request) { Cells.erase(Change.Key); }
		}
		for (std::size_t I = 0; I < Adds.size(); ++I)
		{
			const auto& A = Adds[I];
			A.Entry->second = { static_cast<std::uint32_t>(Rows.size()),
				A.Cell ? static_cast<std::uint32_t>(A.Cell->Members.size()) : 0u };
			if (A.Cell) { A.Cell->Members.push_back(A.Entry); }
			Rows.push_back({ Spawns[I].Position, A.Entity, A.Entry, A.Cell });
		}
	}

	IECSRegistry& Registry;
	FProxyLibrary& Library;
	FWorldOriginState State;
	// Pool small nodes only. A large hash bucket array must not reserve an
	// entire pool of equally large arrays. MSVC nodes have two list links.
	static constexpr auto KNodeBytes = std::bit_ceil(sizeof(FEntry) + 2 * sizeof(void*));
	ProxyDetail::FPoolSource SourceMemory;
	std::pmr::unsynchronized_pool_resource Pool{ { KChunkBytes / KNodeBytes, KNodeBytes }, &SourceMemory };
	FDirectory Directory{ &Pool };
	std::map<FWorldCell3d, FCell, FLess> Cells;
	std::vector<FRow> Rows;
	std::vector<FMove> Moves;
	std::vector<FEntry*> Drops;
	std::vector<FAdd> Adds;
	std::vector<FCell*> PendingCells;
};

} // namespace Maho::Simulation
