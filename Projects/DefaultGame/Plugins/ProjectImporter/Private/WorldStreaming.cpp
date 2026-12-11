/// @file
/// @brief The Wave A / WorldPartition half of the import: mount the `.mworld` package and keep the live
///        cell statistics the HUD shows.
///
/// The split of responsibility is the WorldPartition plugin's own: `IGameWorld` PARSES the package and
/// registers its cells, `IWorldPartitionService` decides what is streamed in. This file is the thin
/// adapter between those two and the import's own check rows -- deliberately thin, because "how a cell
/// is decided" is not a project decision and "what a converted project directory contains" is not the
/// partition's.
///
/// What a mount does NOT do: it instantiates nothing. A 100k-instance world costs zero ECS rows until
/// the streaming pump walks into it, which is what makes "mount now, walk later" cheap.
#include "ProjectImporterInternal.h"

#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <vector>

namespace Maho
{
namespace ProjectImportDetail
{

void FProjectImporterModule::LoadWaveAPackage()
{
	Maho::FProjectImportResult& Result = *ActiveResult;
	Maho::FProjectManifest&     Manifest = Result.Manifest;
	Maho::FProjectImportStats&  Stats    = Result.Stats;
	std::vector<Maho::FProjectCheck>& Checks = Result.Checks;
	const FImportServices Services = ResolveServices();

	if (Services.World == nullptr || !Config.bMountStreaming)
	{
		return;
	}
	std::string               Error;
	Maho::FLoadedWorldPackage Package;
	const bool                bLoadedPackage =
		Services.World->LoadWorldPackageFromDirectory(Manifest.ProjectDir, Package, &Error);
	Checks.push_back(Maho::FProjectCheck{ bLoadedPackage,
		"GameWorld::LoadWorldPackageFromDirectory parsed the Wave A documents" });
	if (!bLoadedPackage)
	{
		return;
	}
	const Maho::FVec3 Focus = Manifest.PlayerStarts.empty()
		? Maho::FVec3{ 0.0f, 0.0f, 0.0f }
		: Manifest.PlayerStarts.front().Position;
	Stats.bWorldStreamingMounted = Services.World->MountWorldPartitionStreaming(Package, Focus.X,
		Focus.Y, Focus.Z);
	Checks.push_back(Maho::FProjectCheck{ Stats.bWorldStreamingMounted,
		"GameWorld::MountWorldPartitionStreaming registered the spatial partition (cells + LWC)" });
	if (Services.Partition != nullptr)
	{
		Stats.RegisteredCells = Services.Partition->GetStats().CellCount;
	}
	if (!Stats.bWorldStreamingMounted)
	{
		Stats.RegisteredCells = static_cast<std::uint32_t>(Package.RegisteredCellCount);
	}
}

void FProjectImporterModule::UpdateCellStatistics(const Maho::FVec3& Focus)
{
	Maho::FProjectImportStats& Stats = ActiveResult->Stats;
	const FImportServices      Services = ResolveServices();
	if (Services.Partition == nullptr)
	{
		return;
	}
	// The cell window around the player: the SAME query the streaming decision layer uses, so the
	// HUD's "active cells" is the partition's answer rather than a second implementation of it.
	const Maho::FVec3d FocusAbsolute{ static_cast<double>(Focus.X), static_cast<double>(Focus.Y),
		static_cast<double>(Focus.Z) };
	std::vector<Maho::FCellKey> Cells;
	Services.Partition->QueryCellsAt(FocusAbsolute, Cells);
	const Maho::FBox3d          Region{ FocusAbsolute - Maho::FVec3d{ 96.0, 96.0, 96.0 },
		FocusAbsolute + Maho::FVec3d{ 96.0, 96.0, 96.0 } };
	std::vector<Maho::FCellKey> RegionCells;
	Services.Partition->QueryIntersectingCells(Region, RegionCells);
	Stats.ActiveCells = static_cast<std::uint32_t>(RegionCells.size());
}

} // namespace ProjectImportDetail
} // namespace Maho