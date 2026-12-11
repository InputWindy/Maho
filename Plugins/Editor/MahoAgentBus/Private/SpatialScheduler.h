/// @file
/// @brief The L2 of `MahoAgentBus.dll`: the SPATIAL PARTITION SCHEDULER -- a world cell grid with
///        per-cell revisions, soft spatial leases, optimistic-concurrency bookkeeping and the
///        per-session incremental undo / redo stacks.
///
/// Everything in this file runs on the FRAME THREAD only (inside `PumpFrame`). That is not a
/// limitation, it is the design: the concurrency of this plugin lives on the WIRE (100 sockets handled
/// by 2-4 IOCP threads) and inside the per-frame pipeline's `ParallelFor` fan-out. The scheduler state
/// itself stays single-owner, which is why a lease table, a revision counter and an undo stack need no
/// lock at all and cannot drift.
///
/// The four mechanisms, each one existing to answer a specific multi-agent failure mode:
///
///   1. **The cell grid (`FSpatialGrid`).** The terrain height field is cut into `CellTexels x
///      CellTexels` cells (32 by default: `17 x 17 == 289` cells on a `513 x 513` field). A rect maps to
///      the cells it covers DETERMINISTICALLY, which is what lets the pipeline prove that two edits are
///      spatially disjoint and may therefore run on two threads.
///
///   2. **Soft spatial leases (`FLeaseEntry`).** `Additive` is collaborative (any number of sessions may
///      edit the same cells) and `Exclusive` is fine sculpting (only the owner may write). A lease
///      carries an absolute expiry so a crashed / disconnected agent can never dead-lock a cell: the
///      holder is reclaimed the next time the cell is checked.
///
///   3. **Revisions (OCC).** Every cell has a monotonic `Revision`. An overwrite request that carries a
///      non-zero `ExpectedRevision` is rejected with `Conflict` the moment any covered cell moved, so an
///      agent can never silently clobber another agent's work. Additive brushes need no revision: they
///      COMMUTE, which is the entire reason `+1.0f` from 20 agents sums to exactly `+20.0f`.
///
///   4. **Per-session undo (`FAgentUndoStack`).** One bounded stack per `SessionId`, and a record stores
///      the ACTUAL applied delta (`after - before`, already clamped to `[0, HeightScale]`), so undoing a
///      brush that hit the height ceiling restores the exact previous value instead of `-1.0f`. Undo
///      touches only the texels that session wrote -- the other 99 agents' pixels are not even read.
#pragma once

#include <MahoAgentBus/MaspProtocol.h>

#include <Components/StandardComponents.h>
#include <ECS/IECS.h>
#include <Terrain/ITerrain.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

namespace Maho::AgentBus
{

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 1) The world cell grid
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief One cell of the spatial partition grid, in CELL units (not texels).
struct FWorldCellCoord
{
	std::int32_t CX = 0;
	std::int32_t CZ = 0;

	[[nodiscard]] constexpr bool operator==(const FWorldCellCoord& Other) const noexcept
	{
		return CX == Other.CX && CZ == Other.CZ;
	}
};

/// @brief The mutable per-cell state: the OCC revision and the exclusive lease holder.
struct FCellState
{
	std::uint64_t Revision                 = 0;
	std::uint32_t ExclusiveOwnerSessionId  = 0; ///< 0 == nobody holds an exclusive lease
	std::uint64_t LeaseExpireMs            = 0; ///< absolute `steady_clock` milliseconds
};

/// @brief The deterministic terrain-texel -> world-cell partition of one height field.
class FSpatialGrid
{
public:
	/// @brief Binds the grid to a terrain shape (called once by `StartServer`).
	void Configure(std::uint32_t InTerrainResolution, std::uint32_t InCellTexels, float InWorldSizeX,
		float InWorldSizeZ) noexcept
	{
		TerrainResolution = (InTerrainResolution == 0u) ? 1u : InTerrainResolution;
		CellTexels        = (InCellTexels == 0u) ? 32u : InCellTexels;
		WorldSizeX        = InWorldSizeX;
		WorldSizeZ        = InWorldSizeZ;
		CellsX = (TerrainResolution + CellTexels - 1u) / CellTexels;
		CellsZ = CellsX; // the height field is square in every Maho terrain configuration
		Cells.assign(static_cast<std::size_t>(CellsX) * CellsZ, FCellState{});
		bConfigured = true;
	}

	[[nodiscard]] bool          IsConfigured() const noexcept { return bConfigured; }
	[[nodiscard]] std::uint32_t GetCellsX() const noexcept { return CellsX; }
	[[nodiscard]] std::uint32_t GetCellsZ() const noexcept { return CellsZ; }
	[[nodiscard]] std::uint32_t GetCellTexels() const noexcept { return CellTexels; }
	[[nodiscard]] std::uint32_t GetTerrainResolution() const noexcept { return TerrainResolution; }
	[[nodiscard]] float         GetWorldSizeX() const noexcept { return WorldSizeX; }
	[[nodiscard]] float         GetWorldSizeZ() const noexcept { return WorldSizeZ; }

	/// @brief The cell state, or `nullptr` when the coordinate is outside the grid.
	[[nodiscard]] FCellState* FindCell(FWorldCellCoord Coord) noexcept
	{
		if (Coord.CX < 0 || Coord.CZ < 0 || static_cast<std::uint32_t>(Coord.CX) >= CellsX
			|| static_cast<std::uint32_t>(Coord.CZ) >= CellsZ)
		{
			return nullptr;
		}
		return &Cells[static_cast<std::size_t>(Coord.CZ) * CellsX + static_cast<std::uint32_t>(Coord.CX)];
	}

	[[nodiscard]] const FCellState* FindCell(FWorldCellCoord Coord) const noexcept
	{
		return const_cast<FSpatialGrid*>(this)->FindCell(Coord);
	}

	/// @brief The cell a terrain texel belongs to (clamped to the grid).
	[[nodiscard]] FWorldCellCoord TexelToCell(std::uint32_t TexelX, std::uint32_t TexelZ) const noexcept
	{
		FWorldCellCoord Coord;
		Coord.CX = static_cast<std::int32_t>(TexelX / CellTexels);
		Coord.CZ = static_cast<std::int32_t>(TexelZ / CellTexels);
		return Coord;
	}

	/// @brief Calls `Func(FWorldCellCoord)` for every cell the rect touches, in row-major order.
	template <typename TFunc>
	void ForEachCellInRect(const FTerrainTexelRect& Rect, TFunc&& Func) const
	{
		if (Rect.IsEmpty() || CellsX == 0u)
		{
			return;
		}
		const std::uint32_t MaxTexelX = (TerrainResolution == 0u) ? 0u : (TerrainResolution - 1u);
		const std::uint32_t MaxTexelZ = MaxTexelX;
		const std::uint32_t LastX =
			(std::min)(Rect.OffsetX + Rect.Width - 1u, (std::max)(MaxTexelX, Rect.OffsetX));
		const std::uint32_t LastZ =
			(std::min)(Rect.OffsetZ + Rect.Height - 1u, (std::max)(MaxTexelZ, Rect.OffsetZ));
		FWorldCellCoord MinCell = TexelToCell(Rect.OffsetX, Rect.OffsetZ);
		FWorldCellCoord MaxCell = TexelToCell(LastX, LastZ);
		MinCell.CX = (std::max)(MinCell.CX, 0);
		MinCell.CZ = (std::max)(MinCell.CZ, 0);
		MaxCell.CX = (std::min)(MaxCell.CX, static_cast<std::int32_t>(CellsX) - 1);
		MaxCell.CZ = (std::min)(MaxCell.CZ, static_cast<std::int32_t>(CellsZ) - 1);
		for (std::int32_t CellZ = MinCell.CZ; CellZ <= MaxCell.CZ; ++CellZ)
		{
			for (std::int32_t CellX = MinCell.CX; CellX <= MaxCell.CX; ++CellX)
			{
				Func(FWorldCellCoord{ CellX, CellZ });
			}
		}
	}

	/// @brief The MAXIMUM revision over every cell the rect covers (`0` when nothing is covered).
	///
	/// The maximum (not the minimum) is the conservative choice: a single concurrent edit anywhere in
	/// the covered area invalidates an overwrite, which is exactly what "never silently clobber" means.
	[[nodiscard]] std::uint64_t RegionRevision(const FTerrainTexelRect& Rect) const noexcept
	{
		std::uint64_t Maximum = 0;
		ForEachCellInRect(Rect, [this, &Maximum](FWorldCellCoord Coord)
			{
				const FCellState* Cell = FindCell(Coord);
				if (Cell != nullptr && Cell->Revision > Maximum)
				{
					Maximum = Cell->Revision;
				}
			});
		return Maximum;
	}

	/// @brief Increments the revision of every cell the rect covers and returns the new maximum.
	std::uint64_t BumpRegionRevision(const FTerrainTexelRect& Rect) noexcept
	{
		std::uint64_t Maximum = 0;
		ForEachCellInRect(Rect, [this, &Maximum](FWorldCellCoord Coord)
			{
				FCellState* Cell = FindCell(Coord);
				if (Cell != nullptr)
				{
					++Cell->Revision;
					if (Cell->Revision > Maximum)
					{
						Maximum = Cell->Revision;
					}
				}
			});
		return Maximum;
	}

	/// @brief The session that blocks `SessionId` on this rect, or `0` when nothing blocks it.
	///
	/// An EXPIRED exclusive lease is reclaimed here (lazily), which is the mechanism that keeps a
	/// crashed agent from dead-locking a region of the world forever.
	[[nodiscard]] std::uint32_t FindBlockingOwner(const FTerrainTexelRect& Rect, std::uint32_t SessionId,
		std::uint64_t NowMs) noexcept
	{
		std::uint32_t Blocker = 0;
		ForEachCellInRect(Rect, [this, SessionId, NowMs, &Blocker](FWorldCellCoord Coord)
			{
				if (Blocker != 0)
				{
					return;
				}
				FCellState* Cell = FindCell(Coord);
				if (Cell == nullptr || Cell->ExclusiveOwnerSessionId == 0
					|| Cell->ExclusiveOwnerSessionId == SessionId)
				{
					return;
				}
				if (Cell->LeaseExpireMs <= NowMs)
				{
					Cell->ExclusiveOwnerSessionId = 0;
					Cell->LeaseExpireMs           = 0;
					return;
				}
				Blocker = Cell->ExclusiveOwnerSessionId;
			});
		return Blocker;
	}

private:
	std::vector<FCellState> Cells;
	std::uint32_t           CellsX            = 0;
	std::uint32_t           CellsZ            = 0;
	std::uint32_t           CellTexels        = 32;
	std::uint32_t           TerrainResolution = 0;
	float                   WorldSizeX        = 0.0f;
	float                   WorldSizeZ        = 0.0f;
	bool                    bConfigured       = false;
};

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 2) The lease table
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief One active lease: which session, which mode, which cells and when it silently expires.
struct FLeaseEntry
{
	std::uint32_t                    SessionId = 0;
	EMaspLeaseModeType               Mode      = EMaspLeaseModeType::Additive;
	std::uint64_t                    ExpireMs  = 0;
	std::vector<FWorldCellCoord>     Cells;
};

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 3) The per-session incremental undo / redo stack
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief One reversible edit. Exactly one of the payload groups is meaningful, selected by `Type`.
///
/// The brush record stores the ACTUAL applied delta (`after - before`), never the requested one: a brush
/// that pushed a texel into `[0, HeightScale]` clamps, and `-requested` would then over- or under-shoot.
/// Re-applying `-(after - before)` restores the previous value exactly, leaving every other agent's
/// contribution to that texel untouched.
struct FAgentUndoRecord
{
	EMaspUndoOpType   Type = EMaspUndoOpType::None;
	FTerrainTexelRect Rect{};

	/// @brief `TerrainBrush`: the applied delta block. `TerrainSetHeight`: the BEFORE height block.
	std::vector<float> Heights;

	/// @brief `TerrainSetHeight`: the AFTER height block (what a redo re-applies).
	std::vector<float> AfterHeights;

	/// @brief `TerrainSplat`: the before / after splat blocks (`Width * Height * 8` bytes each).
	std::vector<std::uint8_t> SplatBefore;
	std::vector<std::uint8_t> SplatAfter;

	/// @brief `EntityCreate`: the entities to destroy. `EntityDestroy` / `EntityPatch`: the handles.
	///        `PrefabSpawn`: the entities the prefab batch created.
	std::vector<Maho::FEntity> Entities;

	/// @brief `EntityDestroy`: the snapshots needed to rebuild. `EntityPatch`: the BEFORE snapshots.
	///        `PrefabSpawn`: the snapshots a REDO rebuilds the destroyed instance from.
	std::vector<Maho::FTransformComponent>  Transforms;
	std::vector<Maho::FMeshRenderComponent> Meshes;

	/// @brief `EntityPatch`: the AFTER snapshots (a redo re-applies them).
	std::vector<Maho::FTransformComponent>  AfterTransforms;
	std::vector<Maho::FMeshRenderComponent> AfterMeshes;

	// ── M-F1: reflected component patch (`ComponentPatchJson`) ───────────────────────────────────
	//
	// A JSON patch is applied by `IArchiveService::DeserializeRaw(..., Json)`, which mutates the live
	// component in place. The only honest undo image is therefore the BINARY codec's own image of the
	// component: `BeforeBinary` restores the exact previous bytes (transient fields included, because
	// `SerializeRaw` skips them and `DeserializeRaw` never overwrites them) and `AfterBinary` replays
	// the patch for a redo. Storing the JSON text itself would be wrong: a redo must re-apply what the
	// codec actually produced, not re-run a possibly-shifted schema.

	/// @brief `ComponentPatchJson`: the entity whose component was patched.
	Maho::FEntity PatchEntity{};

	/// @brief `ComponentPatchJson`: the component's reflected spelling (`Transform` / `MeshRender` / ...).
	std::string ComponentName;

	/// @brief `ComponentPatchJson`: the binary images the codec produced around the patch.
	std::vector<std::byte> BeforeBinary;
	std::vector<std::byte> AfterBinary;

	// ── M-F1: material slot binding (`MaterialAssign`) ───────────────────────────────────────────

	/// @brief `MaterialAssign`: the entity, the slot and the before / after slot identity.
	Maho::FEntity    MaterialEntity{};
	std::uint32_t    MaterialSlotIndex   = 0;
	Maho::FAssetGuid MaterialBeforeGuid{};
	std::uint32_t    MaterialBeforeCount = 0;
	Maho::FAssetGuid MaterialAfterGuid{};
	std::uint32_t    MaterialAfterCount  = 0;

	/// @brief The cell revision an overwrite committed at (undo of a forced overwrite is revision-checked).
	std::uint64_t CommittedRevision = 0;

	[[nodiscard]] bool IsValid() const noexcept { return Type != EMaspUndoOpType::None; }
};

/// @brief One session's bounded undo / redo pair. Sessions never share a stack.
class FAgentUndoStack
{
public:
	/// @brief How many steps one agent may rewind (the plan's default).
	static constexpr std::size_t KMaxDepth = 64u;

	void PushUndo(FAgentUndoRecord&& Record)
	{
		if (!Record.IsValid())
		{
			return;
		}
		Undo.push_back(std::move(Record));
		while (Undo.size() > KMaxDepth)
		{
			Undo.pop_front();
		}
		// A new edit invalidates the redo branch, exactly like a text editor.
		Redo.clear();
	}

	[[nodiscard]] bool PopUndo(FAgentUndoRecord& OutRecord)
	{
		if (Undo.empty())
		{
			return false;
		}
		OutRecord = std::move(Undo.back());
		Undo.pop_back();
		return true;
	}

	void PushRedo(FAgentUndoRecord&& Record)
	{
		if (!Record.IsValid())
		{
			return;
		}
		Redo.push_back(std::move(Record));
		while (Redo.size() > KMaxDepth)
		{
			Redo.pop_front();
		}
	}

	[[nodiscard]] bool PopRedo(FAgentUndoRecord& OutRecord)
	{
		if (Redo.empty())
		{
			return false;
		}
		OutRecord = std::move(Redo.back());
		Redo.pop_back();
		return true;
	}

	void Clear()
	{
		Undo.clear();
		Redo.clear();
	}

	[[nodiscard]] std::size_t GetUndoDepth() const noexcept { return Undo.size(); }
	[[nodiscard]] std::size_t GetRedoDepth() const noexcept { return Redo.size(); }

private:
	std::deque<FAgentUndoRecord> Undo;
	std::deque<FAgentUndoRecord> Redo;
};

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 4) The M-F1 Staging table
// ══════════════════════════════════════════════════════════════════════════════════════════════════
//
// A Staging is an agent's PRIVATE side of the world: the entities it creates after `StagingBeginReq`
// live in the ECS (so they can be rendered, hit-tested and previewed) but are NOT part of the saved
// world and are NOT in that session's dirty set until `Merge`. That single rule is what lets an agent
// build a 3-entity block, preview it on and off, and then either publish it (Merge) or throw it away
// (Discard) without another agent ever seeing an intermediate state.
//
// The table is FRAME-THREAD ONLY, exactly like the undo stacks: one owner, no lock, no drift.

/// @brief One staging scope: its identity, its owner, its lifecycle and the entities it owns.
///
/// `Entities` is the ownership list (the binding): an entity is "in staging S" iff its handle is in
/// `S.Entities`. Merge / Discard CLEAR that list, which is literally how the binding is released -- a
/// single source of truth is what stops "merged but still bound" from ever being representable.
struct FStagingRecord
{
	std::uint32_t                         StagingId       = 0;
	std::uint32_t                         OwnerSessionId  = 0;
	std::string                           Label;
	EMaspStagingStatusType                StatusType      = EMaspStagingStatusType::Active;
	bool                                  bPreviewVisible = true;
	std::vector<Maho::FEntity>            Entities;

	[[nodiscard]] bool IsActive() const noexcept
	{
		return StatusType == EMaspStagingStatusType::Active;
	}

	/// @brief Appends `Entity` to the ownership list (no duplicates).
	void AddEntity(Maho::FEntity Entity)
	{
		if (!Entity.IsValid())
		{
			return;
		}
		for (const Maho::FEntity& Existing : Entities)
		{
			if (Existing == Entity)
			{
				return;
			}
		}
		Entities.push_back(Entity);
	}

	/// @brief Drops `Entity` from the ownership list; `true` when it was bound.
	bool RemoveEntity(Maho::FEntity Entity)
	{
		const std::size_t Before = Entities.size();
		Entities.erase(std::remove(Entities.begin(), Entities.end(), Entity), Entities.end());
		return Entities.size() != Before;
	}

	void ClearEntities() { Entities.clear(); }
};

/// @brief The whole staging table plus an O(1) entity -> active staging index.
class FStagingTable
{
public:
	/// @brief Opens a new ACTIVE staging owned by `OwnerSessionId`, and returns its id (`>= 1`).
	[[nodiscard]] std::uint32_t Begin(std::uint32_t OwnerSessionId, std::string Label)
	{
		FStagingRecord Record;
		Record.StagingId       = NextStagingId++;
		Record.OwnerSessionId  = OwnerSessionId;
		Record.Label           = std::move(Label);
		Record.StatusType      = EMaspStagingStatusType::Active;
		Record.bPreviewVisible = true;
		const std::uint32_t Id = Record.StagingId;
		Records.push_back(std::move(Record));
		return Id;
	}

	[[nodiscard]] FStagingRecord* Find(std::uint32_t StagingId) noexcept
	{
		for (FStagingRecord& Record : Records)
		{
			if (Record.StagingId == StagingId)
			{
				return &Record;
			}
		}
		return nullptr;
	}

	[[nodiscard]] const FStagingRecord* Find(std::uint32_t StagingId) const noexcept
	{
		return const_cast<FStagingTable*>(this)->Find(StagingId);
	}

	[[nodiscard]] std::vector<FStagingRecord>& GetAll() noexcept { return Records; }
	[[nodiscard]] const std::vector<FStagingRecord>& GetAll() const noexcept { return Records; }

	/// @brief Binds `Entity` to an ACTIVE staging (a no-op when `StagingId` is `0` or not active).
	void Bind(std::uint32_t StagingId, Maho::FEntity Entity)
	{
		if (StagingId == 0u || !Entity.IsValid())
		{
			return;
		}
		FStagingRecord* Record = Find(StagingId);
		if (Record == nullptr || !Record->IsActive())
		{
			return;
		}
		Record->AddEntity(Entity);
		Ownership[MaspEntityKey(Entity.Index, Entity.Generation)] = StagingId;
	}

	/// @brief Releases the binding of ONE entity (used by Merge / Discard and by a destroy).
	void Unbind(Maho::FEntity Entity)
	{
		const std::uint64_t Key = MaspEntityKey(Entity.Index, Entity.Generation);
		const auto          It  = Ownership.find(Key);
		if (It == Ownership.end())
		{
			return;
		}
		if (FStagingRecord* Record = Find(It->second); Record != nullptr)
		{
			(void)Record->RemoveEntity(Entity);
		}
		Ownership.erase(It);
	}

	/// @brief Releases every binding of `StagingId` (Merge / Discard) and returns how many were bound.
	std::uint32_t UnbindAll(std::uint32_t StagingId)
	{
		FStagingRecord* Record = Find(StagingId);
		if (Record == nullptr)
		{
			return 0;
		}
		const std::uint32_t Count = static_cast<std::uint32_t>(Record->Entities.size());
		for (const Maho::FEntity& Entity : Record->Entities)
		{
			Ownership.erase(MaspEntityKey(Entity.Index, Entity.Generation));
		}
		Record->ClearEntities();
		return Count;
	}

	/// @brief The ACTIVE staging that owns `Entity`, or `0` (a merged / discarded binding answers `0`).
	[[nodiscard]] std::uint32_t FindOwningStagingId(Maho::FEntity Entity) const noexcept
	{
		const auto It = Ownership.find(MaspEntityKey(Entity.Index, Entity.Generation));
		if (It == Ownership.end())
		{
			return 0;
		}
		const FStagingRecord* Record = Find(It->second);
		return (Record != nullptr && Record->IsActive()) ? It->second : 0u;
	}

	/// @brief Whether `Entity` is currently held by an UNPUBLISHED (active) staging.
	[[nodiscard]] bool IsHeldByActiveStaging(Maho::FEntity Entity) const noexcept
	{
		return FindOwningStagingId(Entity) != 0u;
	}

	/// @brief Every entity currently held by ANY active staging (the world-save exclusion set).
	void CollectActiveEntities(std::vector<Maho::FEntity>& OutEntities) const
	{
		OutEntities.clear();
		for (const FStagingRecord& Record : Records)
		{
			if (!Record.IsActive())
			{
				continue;
			}
			for (const Maho::FEntity& Entity : Record.Entities)
			{
				OutEntities.push_back(Entity);
			}
		}
	}

	/// @brief Drops every staging scope and every binding (server restart / a full world reload).
	void Clear()
	{
		Records.clear();
		Ownership.clear();
		NextStagingId = 1;
	}

	[[nodiscard]] std::size_t GetCount() const noexcept { return Records.size(); }

private:
	std::vector<FStagingRecord>                       Records;
	std::unordered_map<std::uint64_t, std::uint32_t>  Ownership;
	std::uint32_t                                     NextStagingId = 1;
};

} // namespace Maho::AgentBus