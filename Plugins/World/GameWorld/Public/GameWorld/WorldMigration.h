/// @file Fixed-step translations and destruction across resident cells.
/// See docs/ME03_MIGRATION.md for ownership, precision and publication rules.
#pragma once

#include <GameWorld/SimulationSpatial.h>
#include <GameWorld/SpatialSave.h>
#include <GameWorld/WorldActivity.h>
#include <GameWorld/WorldObjects.h>
#include <GameWorld/WorldStreaming3d.h>

namespace Maho
{

enum class EMigrationStatusType : std::uint8_t
{
	Ready, Committed, NoChange, Stale, Conflict, InvalidClosure, NotResident, InvalidShape,
	Busy, CapacityExceeded
};

struct FMigrationCommand3d
{
	FEntityGuid Id;
	FEntity Primary;
	// Absolute position. An empty destination destroys the whole logical object.
	std::optional<FVec3d> Destination;
};

/// Owned values only. A reader may retain the entire closure across structural
/// changes. No ECS address, map iterator or mutable index node escapes.
struct FMigrationObject3d
{
	FSpatialSaveDirectory::FValue State;
	std::shared_ptr<const FStreamPayload3d> Source, Target;
	std::vector<FEntity> Parts;
	std::vector<Simulation::FSpatialShape> Shapes;
	std::optional<std::size_t> ExpandedChildren;
};

class FWorldMigration3d
{
	using EStatus = EMigrationStatusType;
	using FShape = Simulation::FSpatialShape;
	using FKey = Simulation::FSpatialKey;
	using FRow = FSpatialObjectState;
	using FClosure = std::map<FEntityGuid, FMigrationObject3d>;
	struct FOwner {};

public:
	/// One project-authored axis-aligned box offset per part in fixed orientation.
	/// Always regenerate from the offset, never accumulate float translations.
	using FProxies = std::map<FKey, FBox3d>;

	class FBatch
	{
		friend class FWorldMigration3d;
	public:
		[[nodiscard]] std::uint64_t Revision() const noexcept
		{
			return (std::max)({ Logical, Spatial, Active });
		}
		[[nodiscard]] const FClosure& Objects() const noexcept { return Rows; }
		[[nodiscard]] std::size_t EdgesVisited() const noexcept { return Edges; }
		[[nodiscard]] std::size_t PartsChanged() const noexcept { return Members.size(); }

	private:
		std::shared_ptr<const FOwner> Owner;
		std::uint64_t Logical{}, Spatial{}, Active{}, Streaming{};
		std::size_t Edges{};
		FClosure Rows;
		std::vector<FRow> Upserts;
		std::vector<FEntityGuid> Deletes;
		std::vector<FActivityMember3d> Members;
		std::vector<FShape> Updates;
		std::vector<FKey> Unload;
		std::vector<std::pair<FEntity, FVec3>> Positions;
	};

	using FTicket = std::shared_ptr<const FBatch>;

	FWorldMigration3d(IGameWorld& InWorld, FWorldObjects& InObjects, const FWorldStreaming3d& InStream,
		FSpatialSaveDirectory& InSave, FWorldActivity3d& InActivity, Simulation::FSpatialIndex& InIndex,
		const FProxies& InBoxes, FWorldOriginState InOrigin)
		: World(InWorld), Objects(InObjects), Stream(InStream), Save(InSave), Activity(InActivity),
		  Index(InIndex), Boxes(InBoxes), Origin(InOrigin) {}

	FWorldMigration3d(const FWorldMigration3d&) = delete;
	FWorldMigration3d& operator=(const FWorldMigration3d&) = delete;

	/// Protected read phase. The ticket is immutable and may be queued or
	/// retained by a reader. No consumer holds an activity write reservation.
	[[nodiscard]] EStatus Capture(std::span<const FMigrationCommand3d> Commands, FTicket& Out) const
	{
		Out.reset();
		if (!Compatible() || Commands.empty())
		{
			return EStatus::Conflict;
		}
		auto Batch = std::make_shared<FBatch>();
		Batch->Owner = Owner;
		Batch->Logical = Save.Revision();
		Batch->Spatial = Index.Revision();
		Batch->Active = Activity.GetRevision();
		Batch->Streaming = Stream.GetRevision();
		FEdits Edits;
		std::vector<FEntityGuid> Queue;
		for (const auto& Command : Commands)
		{
			const auto* Node = Objects.Find(Command.Id);
			if (!Node || Node->Parts.empty() || Node->Parts.front() != Command.Primary)
			{
				return EStatus::Stale;
			}
			if (!Edits.emplace(Command.Id, Command.Destination).second)
			{
				return EStatus::Conflict;
			}
		}

		// Destruction cuts propagation. An explicit surviving child may only
		// specify the position implied by its moving parent, or move as an orphan.
		for (const auto& [Id, Position] : Edits)
		{
			const auto Value = Save.Find(Id);
			if (!Value) { return EStatus::InvalidClosure; }
			if (!Position || !Value->Parent.IsValid()) { Queue.push_back(Id); }
		}
		const auto Expanded = Expand(Edits, Queue, *Batch);
		if (Expanded != EStatus::Ready) { return Expanded; }
		for (const auto& [Id, Destination] : Edits)
		{
			if (!Batch->Rows.contains(Id)) { return EStatus::Conflict; }
			const auto Result = Stage(Id, Destination, Edits, *Batch);
			if (Result != EStatus::Ready) { return Result; }
		}

		// Strong edges constrain residency. They do not imply spatial attachment.
		// Weak references are pure GUIDs, resolved only by their consumers.
		for (std::size_t I = 0; I < Queue.size(); ++I)
		{
			const auto Id = Queue[I];
			auto& Row = Batch->Rows.at(Id);
			if (!Row.State)
			{
				const auto Status = Read(Id, Row);
				if (Status != EStatus::Ready) { return Status; }
			}
			const auto Require = [&](FEntityGuid Other)
			{
				++Batch->Edges;
				if (Batch->Rows.try_emplace(Other).second) { Queue.push_back(Other); }
			};
			if (Row.State->Parent.IsValid()) { Require(Row.State->Parent); }
			if (!Deleted(Edits, Id))
			{
				for (const auto Ref : Row.State->References)
				{
					if (Deleted(Edits, Ref)) { return EStatus::InvalidClosure; }
					Require(Ref);
				}
			}
		}
		if (Batch->Members.empty()) { return EStatus::NoChange; }
		Out = std::move(Batch);
		return EStatus::Ready;
	}

	/// Single writer, after job join and BeginFrame. No callbacks or other
	/// writes during publication. A rejected batch can be retried if still current.
	[[nodiscard]] EStatus Apply(const FTicket& Ticket, std::uint64_t Step)
	{
		if (!Ticket || Ticket->Owner != Owner || !Compatible() || Ticket->Streaming != Stream.GetRevision()
			|| Ticket->Logical != Save.Revision() || Ticket->Spatial != Index.Revision()
			|| Ticket->Active != Activity.GetRevision()
			|| Step != World.GetRegistry()->GetCurrentFrame())
		{
			return EStatus::Stale;
		}
		const auto& Batch = *Ticket;
		if (Batch.Revision() == (std::numeric_limits<std::uint64_t>::max)()) { return EStatus::CapacityExceeded; }
		for (const auto& [Id, Row] : Batch.Rows)
		{
			if (Save.Find(Id) != Row.State || Stream.Acquire(Row.Source->Ticket.Key) != Row.Source
				|| (Row.Target && Stream.Acquire(Row.Target->Ticket.Key) != Row.Target)
				|| !Matches(Row))
			{
				return EStatus::Stale;
			}
		}

		FSpatialSaveDirectory::FBatch Changes;
		if (!Save.Prepare(Batch.Upserts, Batch.Deletes, Changes) || !Changes.ChangeCount())
		{
			return EStatus::InvalidClosure;
		}
		auto& Registry = *World.GetRegistry();
		if (Registry.ReadChanges({}).Status == EChangeStatusType::Pending) { return EStatus::Busy; }
		if (!Registry.PrepareChanges(Batch.Positions.size(), Batch.Unload.size()))
		{
			return EStatus::CapacityExceeded;
		}

		const auto Next = Batch.Revision() + 1;
		const auto Status = Activity.PreparePublish({ Save.WorldId(), Next, Step, {}, Batch.Members }, Stream.GetPartition());
		if (Status != EActivityStatusType::Ready)
		{
			if (Status == EActivityStatusType::Busy) { return EStatus::Busy; }
			if (Status == EActivityStatusType::CapacityExceeded) { return EStatus::CapacityExceeded; }
			return EStatus::InvalidClosure;
		}
		struct FReservation
		{
			FWorldActivity3d& Owner;
			~FReservation() { Owner.CancelPublish(); }
		} Reservation{ Activity };

		// Publish validates every key and reserves its refit list before writing.
		// From the first index mutation to barrier exit all work is non-failing.
		if (!Index.Publish(Save.WorldId(), Batch.Spatial, Next, Batch.Updates, {}, Batch.Unload))
		{
			return EStatus::InvalidShape;
		}
		for (const auto& [Part, Position] : Batch.Positions)
		{
			Registry.GetComponent<FTransformComponent>(Part)->Position = Position;
		}
		for (const auto Id : Batch.Deletes)
		{
			if (!Objects.Destroy(World, Batch.Rows.at(Id).Parts.front())) { std::terminate(); }
		}
		if (!Save.Commit(Changes, Next) || !Registry.PublishChanges()) { std::terminate(); }
		Activity.CommitPublish();
		return EStatus::Committed;
	}

private:
	using FEdits = std::map<FEntityGuid, std::optional<FVec3d>>;

	const std::shared_ptr<const FOwner> Owner = std::make_shared<FOwner>();
	IGameWorld& World;
	FWorldObjects& Objects;
	const FWorldStreaming3d& Stream;
	FSpatialSaveDirectory& Save;
	FWorldActivity3d& Activity;
	Simulation::FSpatialIndex& Index;
	const FProxies& Boxes;
	FWorldOriginState Origin;

	[[nodiscard]] bool Compatible() const noexcept
	{
		const auto Grid = Stream.GetPartition().GetGrid();
		return Save.Revision() && Activity.GetRevision() && Index.Revision() && Index.World() == Save.WorldId()
			&& Stream.GetWorld() == Save.WorldId() && Grid.Origin == Save.Grid().Origin
			&& Grid.CellSize == Save.Grid().CellSize && World.GetRegistry();
	}

	static bool Deleted(const FEdits& Edits, FEntityGuid Id)
	{
		const auto It = Edits.find(Id);
		return It != Edits.end() && !It->second;
	}

	[[nodiscard]] EStatus Expand(FEdits& Edits, std::vector<FEntityGuid>& Queue, FBatch& Batch) const
	{
		for (std::size_t I = 0; I < Queue.size(); ++I)
		{
			const auto Id = Queue[I];
			auto& Row = Batch.Rows[Id];
			const auto Status = Read(Id, Row);
			if (Status != EStatus::Ready) { return Status; }
			const auto& Destination = Edits.at(Id);
			if (Destination && *Destination == Row.State->Position) { continue; }

			EStatus Result = EStatus::Ready;
			Row.ExpandedChildren = 0;
			Save.ForEachChild(Id, [&](FEntityGuid Child)
			{
				++*Row.ExpandedChildren;
				++Batch.Edges;
				if (Deleted(Edits, Child)) { return; }
				const auto State = Save.Find(Child);
				if (!State || !Objects.Find(Child))
				{
					Result = EStatus::InvalidClosure;
					return;
				}
				const auto Position = Destination
					? *Destination + (State->Position - Row.State->Position) : State->Position;
				const auto [At, Inserted] = Edits.emplace(Child, Position);
				if (!Inserted && Destination && *At->second != Position)
				{
					Result = EStatus::Conflict;
					return;
				}
				Queue.push_back(Child);
			});
			if (Result != EStatus::Ready) { return Result; }
			// Every enumerated child also checks its actual parent in Matches.
			// The count closes the other direction without scanning siblings twice.
			if (*Row.ExpandedChildren != Objects.Find(Id)->Children.size()) { return EStatus::InvalidClosure; }
		}
		return EStatus::Ready;
	}

	[[nodiscard]] EStatus Read(FEntityGuid Id, FMigrationObject3d& Row) const
	{
		Row.State = Save.Find(Id);
		const auto* Node = Objects.Find(Id);
		if (!Row.State || !Node || Node->Parts.empty()
			|| (!Row.State->ExtraParts.empty() && Node->Parts.size() - 1 != Row.State->ExtraParts.size()))
		{
			return EStatus::InvalidClosure;
		}
		Row.Source = Stream.Acquire(Row.State->Cell);
		if (!Row.Source) { return EStatus::NotResident; }
		Row.Parts = Node->Parts;
		Row.Shapes.resize(Row.Parts.size());
		if (!Index.ReadShapes(Id, Row.Shapes)) { return EStatus::InvalidShape; }
		for (std::size_t I = 0; I < Row.Parts.size(); ++I)
		{
			if (Row.Shapes[I].Part != I || Row.Shapes[I].Type != Simulation::ESpatialShapeType::Box)
			{
				return EStatus::InvalidShape;
			}
		}
		return Matches(Row) ? EStatus::Ready : EStatus::InvalidClosure;
	}

	[[nodiscard]] static FSpatialPartPose Pose(const FRow& Row, std::size_t Part) noexcept
	{
		return Part == 0 || Row.ExtraParts.empty() ? Row.Pose() : Row.ExtraParts[Part - 1];
	}

	[[nodiscard]] bool Place(const FVec3d& Position, FShape& Shape, FBox3d& Bounds) const
	{
		const auto It = Boxes.find({ Shape.Id, Shape.Part });
		if (It == Boxes.end()) { return false; }
		Bounds = { Position + It->second.Min, Position + It->second.Max };
		return TryWorldRelative(Origin, Bounds.Min, Shape.A) && TryWorldRelative(Origin, Bounds.Max, Shape.B)
			&& Simulation::SpatialDetail::Usable(Shape);
	}

	[[nodiscard]] bool Matches(const FMigrationObject3d& Row) const
	{
		const auto& Value = *Row.State;
		const auto* Node = Objects.Find(Value.Id);
		const auto Equal = FSpatialPartPose::Equal;
		if (!Node || Node->Parts != Row.Parts || Node->Parent != Value.Parent
			|| (Row.ExpandedChildren && *Row.ExpandedChildren != Node->Children.size())
			|| (Value.Parent.IsValid() && (!Equal(Node->Local.Position, Value.Local.Position)
				|| !Equal(Node->Local.RotationEuler, Value.Local.RotationEuler)
				|| !Equal(Node->Local.Scale, Value.Local.Scale))))
		{
			return false;
		}
		const auto& Registry = std::as_const(*World.GetRegistry());
		for (std::size_t I = 0; I < Row.Parts.size(); ++I)
		{
			const auto Part = Row.Parts[I];
			const auto* Transform = Registry.GetComponent<FTransformComponent>(Part);
			const auto Expected = Pose(Value, I);
			FVec3 Relative;
			auto Shape = Row.Shapes[I];
			FBox3d Bounds;
			if (Objects.Find(Part) != Node || !Transform || !TryWorldRelative(Origin, Expected.Position, Relative)
				|| !Equal(Relative, Transform->Position) || !Equal(Expected.Scale, Transform->Scale)
				|| !Equal(Expected.RotationEuler, Transform->RotationEuler)
				|| !Place(Expected.Position, Shape, Bounds) || !Equal(Shape.A, Row.Shapes[I].A)
				|| !Equal(Shape.B, Row.Shapes[I].B)
				|| !Activity.Matches({ Part, Value.Cell, Row.Source->Ticket.Request, Bounds }))
			{
				return false;
			}
		}
		return true;
	}

	[[nodiscard]] EStatus Stage(FEntityGuid Id, const std::optional<FVec3d>& Destination,
		const FEdits& Edits, FBatch& Batch) const
	{
		auto& Row = Batch.Rows.at(Id);
		const auto& Old = *Row.State;
		const auto Request = Row.Source->Ticket.Request;
		if (!Destination)
		{
			Batch.Deletes.push_back(Id);
			for (std::size_t I = 0; I < Row.Parts.size(); ++I)
			{
				Batch.Members.push_back({ Row.Parts[I], Old.Cell, 0, {}, Request });
				Batch.Unload.push_back({ Id, static_cast<std::uint32_t>(I) });
			}
			return EStatus::Ready;
		}
		auto& Next = Batch.Upserts.emplace_back(Old);
		if (Deleted(Edits, Old.Parent))
		{
			Next.Parent = {};
			Next.Local = {};
		}
		Next.Position = *Destination;
		if (!TryWorldCell(Save.Grid(), Next.Position, Next.Cell)) { return EStatus::InvalidClosure; }
		Row.Target = Stream.Acquire(Next.Cell);
		if (!Row.Target) { return EStatus::NotResident; }
		if (Next.Position == Old.Position) { return EStatus::Ready; }
		for (auto& Part : Next.ExtraParts)
		{
			Part.Position = Next.Position + (Part.Position - Old.Position);
		}
		const auto* Cell = Stream.GetPartition().Find(Next.Cell);
		for (std::size_t I = 0; I < Row.Parts.size(); ++I)
		{
			const auto Position = Pose(Next, I).Position;
			auto Shape = Row.Shapes[I];
			FBox3d Bounds;
			FVec3 Relative;
			if (!TryWorldRelative(Origin, Position, Relative) || !Place(Position, Shape, Bounds))
			{
				return EStatus::InvalidShape;
			}
			if (!Cell || !Cell->bLoaded || !Cell->Bounds.Contains(Bounds.Min) || !Cell->Bounds.Contains(Bounds.Max))
			{
				return EStatus::NotResident;
			}
			Batch.Positions.emplace_back(Row.Parts[I], Relative);
			Batch.Updates.push_back(Shape);
			Batch.Members.push_back({ Row.Parts[I], Next.Cell, Row.Target->Ticket.Request, Bounds, Request });
		}
		return EStatus::Ready;
	}
};
} // namespace Maho
