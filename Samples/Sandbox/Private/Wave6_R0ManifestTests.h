/// @file
/// @brief Wave 6 / R0: batch B's GRID-NAME SEMANTICS, graded through the public services.
///
/// `Plugins/World/GameWorld/Private/WorldStreamingBridge.cpp` replaced two `Name ==
/// "MainArch"` branches with ONE resolver, `FindGridIndex`, whose contract has exactly three clauses:
///   1. an EMPTY grid name means "the package's default grid", which is the FIRST grid the manifest
///      declares (document order IS the data, so a project re-orders a document instead of editing code);
///   2. a non-empty name must match exactly, and index 0 is a legitimate answer -- the resolver never
///      guesses;
///   3. an UNDECLARED name is `KInvalidGridIndex`, and the caller counts the entry as skipped. The old
///      behaviour fell back to `"MainArch"` and then to index 0, which silently teleported an instance
///      into a layer nobody authored it in (the "instances appear in the wrong cell / the world has
///      holes" bug) -- so "was it skipped, and was it skipped as exactly ONE entry" is the whole point.
///
/// WHY THIS SUITE GOES THROUGH `MountWorldPartitionStreaming` + `QueryCellsAt` AND NOT THE FUNCTION:
/// `FindGridIndex` is a file-local function of a plugin `.cpp` with no public entry; a Sandbox must not
/// link `GameWorld.lib` (R3) and must not re-implement the resolver (a second copy is a second truth
/// source and would grade itself). What it CAN observe is the resolver's entire consequence at the only
/// layer that matters: which `(GridIndex, Level, CoordX, CoordY)` cells the mount registers, and which
/// entities the streaming pump then instantiates. `FCellKey::GridIndex` is exactly the value the
/// resolver returned, so clauses 1 and 2 are read back as data instead of asserted against a copy.
///
/// The "counted" half of clause 3: the plugin keeps the skip count as one `MAHO_LOG_WARN` line and
/// exposes no counter (`Projects/**` is outside this batch's write whitelist, so no counter could be
/// added). The observable it does expose is `FLoadedWorldPackage::TotalInstanceCount` (every instance
/// the documents declared) against `IGameWorld::GetEntityCount()` (every instance that actually became
/// an entity): a world that skipped exactly one entry reports `Total - spawned == 1` forever, which is
/// the same number the warning prints.
#pragma once

#include <Core/Module/Module.h>
#include <GameWorld/IGameWorld.h>
#include <WorldPartition/IWorldPartition.h>

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <string>
#include <string_view>
#include <vector>

namespace MahoSandboxWave6
{

namespace
{

/// @brief Does `Cells` contain a registered cell of `GridIndex` at level 0?
[[nodiscard]] bool HasCellInGrid(const std::vector<Maho::FCellKey>& Cells, std::uint32_t GridIndex)
{
	return std::any_of(Cells.begin(), Cells.end(), [GridIndex](const Maho::FCellKey& Key)
	{
		return Key.GridIndex == GridIndex && Key.Level == 0;
	});
}

/// @brief The level-0 cells the service ACTUALLY registered at `Position`.
///
/// `QueryCellsAt` is a coordinate query, not a membership query: it answers one candidate key per grid per
/// level whether or not anything was ever registered there (that is what its own contract says -- "whether
/// it is registered is for the caller to determine"). `FindCell` is the membership half, so the pair below
/// is the honest "which grids hold a cell at this point" question -- and it stays the SERVICE's own
/// quantization on both sides, never a second copy of `CoordX = floor(X / CellSize)`.
[[nodiscard]] std::vector<Maho::FCellKey> RegisteredLevel0CellsAt(
	const Maho::IWorldPartitionService& Partition, const Maho::FVec3d& Position)
{
	std::vector<Maho::FCellKey> Candidates;
	Partition.QueryCellsAt(Position, Candidates);
	std::vector<Maho::FCellKey> Registered;
	for (const Maho::FCellKey& Key : Candidates)
	{
		if (Key.Level == 0 && Partition.FindCell(Key) != nullptr)
		{
			Registered.push_back(Key);
		}
	}
	return Registered;
}

} // namespace

/// @brief Batch B's `FindGridIndex` contract: default grid / exact match / undeclared-and-counted.
///
/// CPU only: no device, no RHI, no Render. It installs the same `GameWorld` + `WorldPartition` stack the
/// Wave A streaming suite uses (anonymously, through `FModuleManager`), writes one synthetic converted
/// project into the repo's gitignored `Saved/` scratch root, and reads the resolver's answers back out of
/// the partition service's own cell table.
void RunWave6R0GridSemanticsTests()
{
	Maho::FModuleManager Modules;
	Modules.SetShadowCopyEnabled(true);

	// Install only what is not already live: `InstallBatch` rejects a duplicate module outright, and a
	// previous suite in this process may legitimately have kept one of these up.
	const std::array<std::string_view, 9> Stack{ "ECS", "Asset", "StandardAssets", "Log", "Config",
		"Paths", "Name", "WorldPartition", "GameWorld" };
	std::vector<std::string_view> Missing;
	for (const std::string_view Name : Stack)
	{
		if (!Modules.IsInstalled(Name))
		{
			Missing.push_back(Name);
		}
	}
	Expect(Modules.InstallBatch(Missing) && Modules.IsInstalled("GameWorld")
			&& Modules.IsInstalled("WorldPartition"),
		"W6.R0: GameWorld.dll + WorldPartition.dll installed anonymously (zero .lib import)");

	Maho::IGameWorld* const             World     = Maho::GetGameWorld();
	Maho::IWorldPartitionService* const Partition = Maho::GetWorldPartitionService();
	Expect(World != nullptr && Partition != nullptr,
		"W6.R0: IGameWorld and IWorldPartitionService are both live");
	if (World == nullptr || Partition == nullptr)
	{
		Modules.UninstallAll();
		return;
	}

	// ── The fixture: two grids (so "default" and "exact" give DIFFERENT answers) + three instances ──
	//
	// Positions are chosen so that each instance lands in a cell no other instance touches, which is what
	// lets one `QueryCellsAt` call answer "which grid did this entry resolve to" without ambiguity.
	std::error_code           CwdError;
	std::filesystem::path     ScratchBase = std::filesystem::current_path(CwdError);
	if (CwdError)
	{
		ScratchBase = std::filesystem::path(".");
	}
	const std::filesystem::path TempRoot = ScratchBase / "Saved" / "Wave6R0GridSemanticsTest";
	{
		std::error_code RemoveError;
		std::filesystem::remove_all(TempRoot, RemoveError);
	}
	const std::filesystem::path ContentRoot = TempRoot / "Content" / "Worlds" / "Wave6";

	const std::string WorldDocument = R"json({
  "$type": "FWorldDocument",
  "$version": 1,
  "worldGuid": "5d0f3c9a1e7b4826a3c5e7d9b1f30000",
  "displayName": "Wave6_R0GridSemantics",
  "contentRoot": "Content/Worlds/Wave6",
  "worldBounds": { "min": [-1024.0, -1024.0, -128.0], "max": [4096.0, 4096.0, 512.0] },
  "lwc": { "origin": [0.0, 0.0, 0.0], "tileSize": 16384.0 },
  "grids": [
    { "gridName": "FirstGrid", "gridType": "SmallProps", "cellSize": 64.0, "loadingRange": 4096.0, "maxLevelCount": 0, "priority": 0 },
    { "gridName": "SecondGrid", "gridType": "MainArch", "cellSize": 256.0, "loadingRange": 4096.0, "maxLevelCount": 0, "priority": 10 }
  ]
})json";

	// `Inst_DefaultGrid` deliberately OMITS `gridName`: an absent key parses to the empty name, which is
	// clause 1. `Inst_ExactGrid` names the SECOND grid, so an implementation that always answered 0 (or
	// always answered "the only grid") would be caught instead of accidentally agreeing.
	const std::string SceneManifest = R"json({
  "$type": "FWorldSceneManifest",
  "$version": 1,
  "worldName": "Wave6_R0GridSemantics",
  "sourceEngine": "UnrealEngine",
  "worldBoundsMin": [-1024.0, -1024.0, -128.0],
  "worldBoundsMax": [4096.0, 4096.0, 512.0],
  "meshes": [
    { "meshId": "SM_Probe", "relativePath": "Content/Meshes/SM_Probe.glb",
      "assetGuid": "00112233445566778899aabbccddeeff" }
  ],
  "instances": [
    { "name": "Inst_DefaultGrid", "entityGuid": "11111111111111111111111111111111",
      "meshGuid": "00112233445566778899aabbccddeeff", "translation": [32.0, 32.0, 0.0] },
    { "name": "Inst_ExactGrid", "entityGuid": "22222222222222222222222222222222",
      "meshGuid": "00112233445566778899aabbccddeeff", "translation": [1000.0, 1000.0, 0.0],
      "gridName": "SecondGrid" },
    { "name": "Inst_UndeclaredGrid", "entityGuid": "33333333333333333333333333333333",
      "meshGuid": "00112233445566778899aabbccddeeff", "translation": [1500.0, 1500.0, 0.0],
      "gridName": "NoSuchGrid" }
  ]
})json";

	const bool bWroteFixture = WriteTextFile(ContentRoot / "main.mworld", WorldDocument)
		&& WriteTextFile(ContentRoot / "world_scene_manifest.json", SceneManifest);
	Expect(bWroteFixture, "W6.R0: the two-document fixture was written (mworld + manifest)");

	Maho::FLoadedWorldPackage Package;
	std::string                LoadError;
	Expect(World->LoadWorldPackageFromDirectory(ContentRoot.generic_string(), Package, &LoadError),
		"W6.R0: LoadWorldPackageFromDirectory accepts the fixture");

	// The declaration ORDER is the data clause 1 reads: index 0 must be the first grid in the document.
	Expect(Package.Grids.size() == 2u && Package.Grids[0].Name == "FirstGrid"
			&& Package.Grids[1].Name == "SecondGrid",
		"W6.R0: the two grids parsed in DOCUMENT order (index 0 == 'FirstGrid', index 1 == 'SecondGrid')");
	Expect(Package.Manifest.Instances.size() == 3u && Package.TotalInstanceCount == 3u,
		"W6.R0: all three instances parsed (one with an absent gridName, one exact, one undeclared)");

	// An absent `gridName` really is the EMPTY name (clause 1's input), not the literal "FirstGrid".
	Expect(Package.Manifest.Instances.size() == 3u && Package.Manifest.Instances[0].GridName.empty()
			&& Package.Manifest.Instances[1].GridName == "SecondGrid"
			&& Package.Manifest.Instances[2].GridName == "NoSuchGrid",
		"W6.R0: the manifest's grid names are '', 'SecondGrid', 'NoSuchGrid' (default / exact / undeclared)");

	Expect(World->MountWorldPartitionStreaming(Package, 0.0, 0.0, 0.0),
		"W6.R0: MountWorldPartitionStreaming accepted the package");
	Expect(World->GetEntityCount() == 0u,
		"W6.R0: mounting spawns NOTHING (the pump is what instantiates)");

	// ── Clause 1: an EMPTY name resolves to grid 0 ────────────────────────────────────────────────
	const Maho::FVec3d DefaultPos{ 32.0, 32.0, 0.0 };
	const Maho::FVec3d ExactPos{ 1000.0, 1000.0, 0.0 };
	const Maho::FVec3d UndeclaredPos{ 1500.0, 1500.0, 0.0 };

	std::vector<Maho::FCellKey> CellsAtDefault =
		RegisteredLevel0CellsAt(*Partition, DefaultPos);
	Expect(CellsAtDefault.size() == 1u && HasCellInGrid(CellsAtDefault, 0u),
		"W6.R0: an EMPTY gridName lands in grid 0 ('FirstGrid', the first declared grid)");
	Expect(!HasCellInGrid(CellsAtDefault, 1u),
		"W6.R0: the default name did NOT drift into grid 1 (the default is index 0, not 'any grid')");

	// ── Clause 2: an EXACT name resolves to its own index ─────────────────────────────────────────
	std::vector<Maho::FCellKey> CellsAtExact = RegisteredLevel0CellsAt(*Partition, ExactPos);
	Expect(CellsAtExact.size() == 1u && HasCellInGrid(CellsAtExact, 1u),
		"W6.R0: 'SecondGrid' lands in grid 1 -- an exact match, not the default grid");
	Expect(!HasCellInGrid(CellsAtExact, 0u),
		"W6.R0: the exact match did NOT also produce a grid-0 cell (no double registration)");

	// ── Clause 3: an UNDECLARED name resolves to KInvalidGridIndex and is SKIPPED, not remapped ───
	const std::vector<Maho::FCellKey> CellsAtUndeclared =
		RegisteredLevel0CellsAt(*Partition, UndeclaredPos);
	Expect(CellsAtUndeclared.empty(),
		"W6.R0: an UNDECLARED gridName registers NO cell at its position (the old code fell back to "
		"index 0 here -- the 'instance in the wrong cell' bug)");
	Expect(Partition->GetCellCount() == 2u,
		"W6.R0: exactly TWO content cells exist (default + exact); the undeclared entry added none");

	// ── The pump: the two resolvable instances become entities, the undeclared one never does ─────
	for (int Frame = 0; Frame < 8; ++Frame)
	{
		(void)World->PumpWorldStreaming(0.0, 0.0, 0.0, 16u);
	}

	Expect(World->GetEntityCount() == 2u,
		"W6.R0: the pump instantiated EXACTLY two entities (the skipped entry produced none)");

	Maho::FEntityGuid DefaultGuid;
	Maho::FEntityGuid ExactGuid;
	Maho::FEntityGuid UndeclaredGuid;
	const bool bParsedGuids = Maho::FEntityGuid::Parse("11111111111111111111111111111111", DefaultGuid)
		&& Maho::FEntityGuid::Parse("22222222222222222222222222222222", ExactGuid)
		&& Maho::FEntityGuid::Parse("33333333333333333333333333333333", UndeclaredGuid);
	Expect(bParsedGuids, "W6.R0: the three fixture guids parse");

	Maho::FEntity Entity;
	Expect(bParsedGuids && World->FindEntityByGuid(DefaultGuid, Entity) && Entity.IsValid(),
		"W6.R0: the EMPTY-name instance was instantiated (a default grid is resolved, never dropped)");
	Expect(bParsedGuids && World->FindEntityByGuid(ExactGuid, Entity) && Entity.IsValid(),
		"W6.R0: the EXACT-name instance was instantiated");
	Expect(bParsedGuids && !World->FindEntityByGuid(UndeclaredGuid, Entity),
		"W6.R0: the UNDECLARED-name instance was SKIPPED (it is not in the ECS world at all)");

	// The skip is COUNTED, not lost: the package declared three instances and the world holds two, so
	// the world reports exactly one skipped entry -- the number the bridge's `MAHO_LOG_WARN` prints.
	const std::size_t Spawned = World->GetEntityCount();
	Expect(Package.TotalInstanceCount == 3u && Spawned + 1u == Package.TotalInstanceCount,
		"W6.R0: the skipped entry is COUNTED (TotalInstanceCount 3 - spawned 2 == 1 skipped), not "
		"silently folded into a neighbouring grid");

	Modules.UninstallAll();
	Expect(Maho::GetGameWorld() == nullptr && Maho::GetWorldPartitionService() == nullptr,
		"W6.R0: both services are withdrawn on unload (zero dangling pointers)");
}

} // namespace MahoSandboxWave6