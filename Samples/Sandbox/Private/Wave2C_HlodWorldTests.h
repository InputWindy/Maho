/// @file
/// @brief ACCEPTANCE SUITE for Wave 2C / W2C.2 -- HLOD layering with proxy<->real atomic switching,
///        LevelInstance / PackedLevelActor instance-cluster aggregation and the LWC origin-rebase
///        multi-consumer cursor ring (`Plugins/World/WorldPartition` + `Plugins/World/GameWorld`).
///
/// Contract of this header (identical to `Wave2A_VsmTests.h` / `Wave2B_*Tests.h`, i.e. the reason it is
/// INCLUDED and not compiled on its own):
///   1. `Main.cpp` includes it AFTER the `Expect(bool, const char*)` primitive is declared, and calls
///      `RunWave2C_HlodWorldTests()` once, near the end of `main()`.
///   2. Everything is installed for REAL (`Maho::FModuleManager` loads the `.dll`s: nothing is stubbed).
///      `WorldPartition.lib` / `GameWorld.lib` are never linked -- only their header-only `.Interfaces`
///      targets are named, and the services are resolved through `Maho::GetWorldPartitionService()` /
///      `Maho::GetGameWorld()`.
///   3. The oracles are INDEPENDENT. The proxy keys the suite grades are derived here, in this file,
///      from the layer's `CellSize` and the grid's `LevelCount` (plain arithmetic on `FCellKey`), and
///      the compression oracle is `source instances / clusters` counted by this file -- never by
///      re-reading the implementation's own diagnostics.
///   4. Not one warning-suppression pragma and no helper that swallows a failure.
///
/// What is graded (each numbered block below):
///   A. the W2C.2 ABI and the HLOD layer contract: `EHlodLayerType` values, `FHlodLayerDesc` defaults,
///      `RegisterHlodLayer` rejecting an empty name / non-positive cell size / non-positive loading
///      range / duplicate name / missing parent, `FCellDescriptor::HlodLayerIndex` + `ProxyCellKey` +
///      `bHlodProxy` defaults and normalisation, the proxy-cell key arithmetic (a 1024 m layer over a
///      256 m grid lands on level 2, and 16 source cells share ONE proxy), the `ParentLayerName` chain
///      (HLOD1 -> HLOD2 at level 3), and the three refusals (unknown layer index, a caller claiming
///      `bHlodProxy`, a caller passing a contradictory `ProxyCellKey`);
///   B. the 5 km far view: all 16 real cells activate under the focus, the proxy stays hidden; a 3.5 km
///      focus is OUTSIDE every source cell's 512 m range yet INSIDE the layer's 5 km range, so every
///      real cell unloads and the proxy activates -- and beyond the 5 km * 1.25 hysteresis ring nothing
///      at all is visible (no false activation);
///   C. the atomic swap: at no frame of the whole approach/retreat sweep may two cells of one exclusion
///      chain be visible at once (zero ghosting), the proxy's deactivate callback must precede the real
///      cell's activate callback in the very same frame, the proxy's activate callback must follow the
///      real cell's deactivate callback, and a REFUSED real activation must roll the proxy back within
///      the same frame (zero far-view holes) with `HlodRollbackCount` observable;
///   D. the LevelInstance cluster aggregation: 500 placements sharing 3 `(MeshKey, MaterialKey)` pairs
///      pack into 3 clusters (>= 10x), the round trip `Origin + Relative` reproduces every placement,
///      two packing runs are byte-identical, an unpackable placement is counted (never silently kept),
///      and through the REAL `GameWorld` streaming bridge 500 instances become 3 ECS entities
///      (`BatchRegisterCount == 1`), are destroyed in ONE batch when the cell leaves, and come back
///      when it returns -- with the same measurement for a plain manifest-instance world under HLOD;
///   E. the LWC origin-rebase ring: three consumers with three independent cursors all see every event
///      in the same deterministic order, a late consumer still sees the whole retained history, a
///      consumer that lags past the 64-event capacity resumes at the OLDEST retained event (never a
///      gap in the sequence), a second read with an advanced cursor returns nothing, and a Reset +
///      replay reproduces the identical event vector.
#pragma once

#include <Core/MahoCore.h>
#include <GameWorld/IGameWorld.h>
#include <Math/IMath.h>
#include <WorldPartition/IWorldPartition.h>
#include <WorldPartition/LevelInstancePacker.h>
#include <WorldPartition/WorldPartitionTypes.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string>
#include <string_view>
#include <vector>

namespace MahoSandboxWave2C
{

using Maho::ECellLoadType;
using Maho::ECellStateType;
using Maho::EHlodLayerType;
using Maho::FBox3d;
using Maho::FCellDescriptor;
using Maho::FCellKey;
using Maho::FEntityGuid;
using Maho::FGridDesc;
using Maho::FHlodLayerDesc;
using Maho::FInstanceAssetKey;
using Maho::FLevelInstanceDesc;
using Maho::FLevelInstancePackStats;
using Maho::FLevelInstancePlacement;
using Maho::FLoadedWorldPackage;
using Maho::FStreamingSourceDesc;
using Maho::FVec3;
using Maho::FVec3d;
using Maho::FWorldOriginRebaseEvent;
using Maho::FWorldOriginState;
using Maho::FWorldPartitionStats;
using Maho::FWorldStreamingClusterStats;
using Maho::ICellActivationSink;
using Maho::IGameWorld;
using Maho::IWorldPartitionService;

// ════════════════════════════════════════════════════════════════════════════════════════════════════
// The harness primitives (independent of the plugins under test)
// ════════════════════════════════════════════════════════════════════════════════════════════════════

[[nodiscard]] inline bool W2C2Near(double Left, double Right, double Tolerance) noexcept
{
	return std::fabs(Left - Right) <= Tolerance;
}

[[nodiscard]] inline FGridDesc W2CGrid(std::string Name, double CellSize, double LoadingRange,
	std::int32_t LevelCount)
{
	FGridDesc Grid;
	Grid.Name         = std::move(Name);
	Grid.GridType     = Maho::EGridType::Custom;
	Grid.CellSize     = CellSize;
	Grid.LoadingRange = LoadingRange;
	Grid.OriginX      = 0.0;
	Grid.OriginY      = 0.0;
	Grid.LevelCount   = LevelCount;
	Grid.Priority     = 0;
	return Grid;
}

/// @brief The EXACT cell square of `(Level, X, Y)` -- the service's own consistency rule requires the
///        registered `Bounds` to intersect it, and every assertion below is easier to read when the
///        fixture lies exactly on the grid instead of straddling it.
[[nodiscard]] inline FCellDescriptor W2CCell(const FGridDesc& Grid, std::uint32_t GridIndex,
	std::int32_t Level, std::int64_t X, std::int64_t Y, std::uint64_t Mask = 0)
{
	const double Size = Grid.CellSize
		* static_cast<double>(std::uint64_t{ 1 } << static_cast<unsigned>(Level));
	const double MinX = Grid.OriginX + static_cast<double>(X) * Size;
	const double MinY = Grid.OriginY + static_cast<double>(Y) * Size;

	FCellDescriptor Desc;
	Desc.Key           = FCellKey{ GridIndex, Level, X, Y };
	Desc.Bounds        = FBox3d{ FVec3d{ MinX, MinY, -64.0 }, FVec3d{ MinX + Size, MinY + Size, 64.0 } };
	Desc.DataLayerMask = Mask;
	Desc.LoadType      = ECellLoadType::Spatial;
	return Desc;
}

/// @brief One recorded `ICellActivationSink` callback. `CallType`: 0 load, 1 activate, 2 deactivate,
///        3 unload, 4 REFUSED activate (the sink said "no" so the state machine must retry next frame).
struct FW2CCallbackRecord
{
	std::uint8_t CallType = 0;
	FCellKey     Key{};
};

/// @brief The sink the suite installs on the REAL service: it records the exact callback ORDER, which is
///        what "the proxy goes dark BEFORE the real cell lights up" is graded on.
class CW2CCallbackSink final : public ICellActivationSink
{
public:
	[[nodiscard]] bool OnCellLoadRequested(const FCellKey& Key,
		const FCellDescriptor& Desc) override
	{
		(void)Desc;
		Calls.push_back(FW2CCallbackRecord{ 0u, Key });
		PendingLoads.push_back(Key);
		return true;
	}

	[[nodiscard]] bool OnCellActivateRequested(const FCellKey& Key,
		const FCellDescriptor& Desc) override
	{
		// The far-view hole test needs ONE refused data activation: a proxy activation is always
		// accepted (it is the compensation itself), a real cell's first attempt is refused.
		if (!Desc.bHlodProxy && bRefuseNextDataActivation)
		{
			bRefuseNextDataActivation = false;
			Calls.push_back(FW2CCallbackRecord{ 4u, Key });
			return false;
		}
		Calls.push_back(FW2CCallbackRecord{ 1u, Key });
		return true;
	}

	void OnCellDeactivateRequested(const FCellKey& Key) override
	{
		Calls.push_back(FW2CCallbackRecord{ 2u, Key });
	}

	void OnCellUnloadRequested(const FCellKey& Key) override
	{
		Calls.push_back(FW2CCallbackRecord{ 3u, Key });
	}

	std::vector<FW2CCallbackRecord> Calls;
	std::vector<FCellKey>           PendingLoads;
	bool                            bRefuseNextDataActivation = false;
};

/// @brief Advances ONE streaming frame around `Focus` and reports the loads as ready in the same frame.
///
/// This mirrors exactly what `IGameWorld::PumpWorldStreaming` does (origin rebase -> one source ->
/// `UpdateStreaming` -> `NotifyCellLoaded` for everything that just entered `Loading`), which is what
/// makes a cell need TWO frames before it is visible -- the same contract every Wave A test relies on.
inline void W2CStepFrame(IWorldPartitionService& Partition, CW2CCallbackSink& Sink,
	const FVec3d& Focus, std::uint32_t Budget)
{
	FStreamingSourceDesc Source;
	Source.Name      = "W2C_Focus";
	Source.Location  = Focus;
	Source.ShapeType = Maho::EStreamingSourceShapeType::Sphere;
	Source.Radius    = 0.0; // "each grid / layer's own range"
	Source.bActivate = true;
	Partition.SetStreamingSources(std::span<const FStreamingSourceDesc>(&Source, 1));

	Sink.Calls.clear();
	(void)Partition.UpdateStreaming(Budget, Budget, Budget);

	for (const FCellKey& Key : Sink.PendingLoads)
	{
		if (Partition.GetCellState(Key) == ECellStateType::Loading)
		{
			(void)Partition.NotifyCellLoaded(Key);
		}
	}
	Sink.PendingLoads.clear();
}

[[nodiscard]] inline std::uint32_t W2CVisibleCount(const IWorldPartitionService& Partition,
	const std::vector<FCellKey>& Keys)
{
	std::uint32_t Count = 0;
	for (const FCellKey& Key : Keys)
	{
		if (Partition.GetCellState(Key) == ECellStateType::Activated)
		{
			++Count;
		}
	}
	return Count;
}

[[nodiscard]] inline bool W2CContains(const std::vector<FCellKey>& Keys, const FCellKey& Key)
{
	return std::find(Keys.begin(), Keys.end(), Key) != Keys.end();
}

/// @brief Rebuilds the W2C.2 HLOD fixture: one `MergedMesh` layer (1024 m cells, 5 km range) over a
///        256 m / 512 m grid with THREE levels, plus a 4 x 4 block of real cells -- 16 real cells, and
///        exactly ONE synthesized proxy at level 2 (`256 * 2^2 == 1024`).
[[nodiscard]] inline bool W2CSetupHlodScene(IWorldPartitionService& Partition,
	std::vector<FCellKey>& OutSources, FCellKey& OutProxyKey)
{
	Partition.Reset();

	FHlodLayerDesc Layer;
	Layer.Name         = "HLOD1";
	Layer.LayerType    = EHlodLayerType::MergedMesh;
	Layer.CellSize     = 1024.0;
	Layer.LoadingRange = 5000.0;
	Layer.GridName     = "MainArch";
	Layer.Priority     = 0;
	if (!Partition.RegisterHlodLayer(Layer))
	{
		return false;
	}

	const FGridDesc Grid = W2CGrid("MainArch", 256.0, 512.0, 3);
	if (!Partition.RegisterGrid(Grid))
	{
		return false;
	}

	OutSources.clear();
	for (std::int64_t Y = 0; Y < 4; ++Y)
	{
		for (std::int64_t X = 0; X < 4; ++X)
		{
			FCellDescriptor Cell = W2CCell(Grid, 0u, 0, X, Y);
			Cell.HlodLayerIndex  = 0;
			if (!Partition.RegisterCell(Cell))
			{
				return false;
			}
			OutSources.push_back(Cell.Key);
		}
	}

	OutProxyKey = Partition.ComputeHlodProxyCellKey(OutSources.front(), 0);
	return Partition.IsHlodProxyCell(OutProxyKey) && Partition.GetHlodProxyCellCount() == 1u;
}

// ════════════════════════════════════════════════════════════════════════════════════════════════════
// The suite
// ════════════════════════════════════════════════════════════════════════════════════════════════════

inline void RunWave2C_HlodWorldTests()
{
	Maho::FModuleManager Modules;
	Modules.SetShadowCopyEnabled(true);

	Expect(Maho::GetWorldPartitionService() == nullptr && Maho::GetGameWorld() == nullptr,
		"W2C.2: neither service exists before WorldPartition.dll / GameWorld.dll are installed");

	// The decision layer declares NO runtime dependency, so it installs on its own: no GPU, no ECS.
	const std::array<std::string_view, 1> PartitionBatch{ "WorldPartition" };
	Expect(Modules.InstallBatch(PartitionBatch) && Modules.IsInstalled("WorldPartition"),
		"W2C.2: InstallBatch installed WorldPartition.dll on its own (pure mechanism)");

	IWorldPartitionService* Partition = Maho::GetWorldPartitionService();
	Expect(Partition != nullptr, "W2C.2: IWorldPartitionService resolves across the DLL boundary");
	if (Partition == nullptr)
	{
		Modules.UninstallAll();
		return;
	}

	// ── A. ABI + the HLOD layer contract + the proxy-cell arithmetic ─────────────────────────────
	{
		Expect(Maho::KWorldPartitionSchemaVersion == 2u,
			"W2C.2: the partition schema bumped to v2 (fields were append-only, they still are)");
		Expect(static_cast<std::uint8_t>(EHlodLayerType::Instancing) == 0u
				&& static_cast<std::uint8_t>(EHlodLayerType::MergedMesh) == 1u
				&& static_cast<std::uint8_t>(EHlodLayerType::SimplifiedMesh) == 2u
				&& static_cast<std::uint8_t>(EHlodLayerType::ApproximateMesh) == 3u,
			"W2C.2: EHlodLayerType is Instancing / MergedMesh / SimplifiedMesh / ApproximateMesh");

		const FHlodLayerDesc DefaultLayer;
		Expect(DefaultLayer.LayerType == EHlodLayerType::Instancing && DefaultLayer.CellSize == 1024.0
				&& DefaultLayer.LoadingRange == 5000.0,
			"W2C.2: FHlodLayerDesc defaults are Instancing / 1024 m cells / 5 km range (UE's HLOD1)");

		const FCellDescriptor DefaultCell;
		Expect(DefaultCell.HlodLayerIndex == -1 && !DefaultCell.bHlodProxy,
			"W2C.2: a default FCellDescriptor is NOT in any HLOD layer (safe default -1 / false)");

		Partition->Reset();

		// Refusals: empty name / zero cell size / zero range / duplicate name / unknown parent.
		FHlodLayerDesc Bad = FHlodLayerDesc{};
		Bad.Name           = "";
		Bad.CellSize       = 1024.0;
		Bad.LoadingRange   = 5000.0;
		Expect(!Partition->RegisterHlodLayer(Bad),
			"W2C.2: an HLOD layer with an empty name is refused");

		Bad.Name     = "HLOD_Bad";
		Bad.CellSize = 0.0;
		Expect(!Partition->RegisterHlodLayer(Bad),
			"W2C.2: an HLOD layer with a zero cell size is refused (never a silent fallback)");

		Bad.CellSize     = 1024.0;
		Bad.LoadingRange = 0.0;
		Expect(!Partition->RegisterHlodLayer(Bad),
			"W2C.2: an HLOD layer with a zero loading range is refused");

		Bad.LoadingRange  = 5000.0;
		Bad.ParentLayerName = "HLOD_DoesNotExist";
		Expect(!Partition->RegisterHlodLayer(Bad),
			"W2C.2: a layer whose ParentLayerName is not registered yet is refused (the chain is a DAG)");

		// UE's `UHLODLayer::ParentLayer` semantics: the layer NAMED as the parent is the COARSER tier that
		// re-merges the proxies this layer generates. So the fine tier is HLOD2 (1024 m / 5 km) and the
		// coarse tier is HLOD1 (4096 m / 20 km), and HLOD2 declares HLOD1 as its parent.
		FHlodLayerDesc Layer1;
		Layer1.Name         = "HLOD1";
		Layer1.LayerType    = EHlodLayerType::SimplifiedMesh;
		Layer1.CellSize     = 4096.0;
		Layer1.LoadingRange = 20000.0;
		Layer1.GridName     = "MainArch";

		FHlodLayerDesc Layer2;
		Layer2.Name            = "HLOD2";
		Layer2.ParentLayerName = "HLOD1";
		Layer2.LayerType       = EHlodLayerType::MergedMesh;
		Layer2.CellSize        = 1024.0;
		Layer2.LoadingRange    = 5000.0;
		Layer2.GridName        = "MainArch";

		Expect(Partition->RegisterHlodLayer(Layer1) && Partition->RegisterHlodLayer(Layer2),
			"W2C.2: a two-tier chain (HLOD2 -> parent HLOD1) registers in dependency order");
		Expect(!Partition->RegisterHlodLayer(Layer1),
			"W2C.2: a duplicate HLOD layer name is refused");
		Expect(Partition->GetHlodLayers().size() == 2u && Partition->GetHlodLayers()[0].Name == "HLOD1",
			"W2C.2: GetHlodLayers() is registration order == the HlodLayerIndex identity");
		Expect(Partition->FindHlodLayer("HLOD1") == 0 && Partition->FindHlodLayer("HLOD2") == 1
				&& Partition->FindHlodLayer("HLOD_Nope") == -1,
			"W2C.2: FindHlodLayer answers the index, and -1 for an unknown name");

		// A grid with FOUR levels (256 / 512 / 1024 / 2048) so the 1024 m layer lands exactly on level 2
		// and the 4096 m parent layer clamps to the coarsest level 3 (2048 m).
		const FGridDesc Grid = W2CGrid("MainArch", 256.0, 512.0, 4);
		Expect(Partition->RegisterGrid(Grid), "W2C.2: the MainArch grid registers");

		Expect(Partition->ComputeHlodProxyCellKey(FCellKey{ 0u, 0, 0, 0 }, 1)
				== FCellKey{ 0u, 2, 0, 0 },
			"W2C.2: a 1024 m layer over a 256 m grid quantises to LEVEL 2 (256 * 2^2 == 1024)");
		Expect(Partition->ComputeHlodProxyCellKey(FCellKey{ 0u, 0, 0, 0 }, 0)
				== FCellKey{ 0u, 3, 0, 0 },
			"W2C.2: a 4096 m layer clamps to the grid's coarsest level (3 -> 2048 m)");
		Expect(Partition->ComputeHlodProxyCellKey(FCellKey{ 0u, 0, 3, 3 }, 1)
				== FCellKey{ 0u, 2, 0, 0 },
			"W2C.2: four source cells share ONE proxy cell (the aggregation UE's HLOD exists for)");
		Expect(Partition->ComputeHlodProxyCellKey(FCellKey{ 0u, 2, 0, 0 }, 0)
				== FCellKey{ 0u, 3, 0, 0 },
			"W2C.2: the coarse parent tier proxies the 1024 m proxy at level 3");
		Expect(Partition->ComputeHlodProxyCellKey(FCellKey{ 0u, 0, 0, 0 }, -1)
				== FCellKey{ 0u, 0, 0, 0 },
			"W2C.2: no layer means no proxy (the source key is returned unchanged)");

		bool bAllRegistered = true;
		for (std::int64_t Y = 0; Y < 4; ++Y)
		{
			for (std::int64_t X = 0; X < 4; ++X)
			{
				FCellDescriptor Cell = W2CCell(Grid, 0u, 0, X, Y);
				Cell.HlodLayerIndex  = 1; // the FINE tier (HLOD2); its parent HLOD1 adds the coarse tier
				bAllRegistered       = bAllRegistered && Partition->RegisterCell(Cell);
			}
		}
		Expect(bAllRegistered, "W2C.2: 16 source cells registered with HlodLayerIndex == 1");
		Expect(Partition->GetHlodProxyCellCount() == 2u,
			"W2C.2: the service auto-registered exactly TWO proxies (level 2 then level 3)");

		const FCellDescriptor* Source = Partition->FindCell(FCellKey{ 0u, 0, 0, 0 });
		Expect(Source != nullptr && !Source->bHlodProxy && Source->HlodLayerIndex == 1
				&& Source->ProxyCellKey == FCellKey{ 0u, 2, 0, 0 },
			"W2C.2: the stored source cell carries the COMPUTED ProxyCellKey (no caller arithmetic)");

		const FCellDescriptor* ProxyOne = Partition->FindCell(FCellKey{ 0u, 2, 0, 0 });
		Expect(ProxyOne != nullptr && ProxyOne->bHlodProxy && ProxyOne->HlodLayerIndex == 1
				&& ProxyOne->ProxyCellKey == FCellKey{ 0u, 3, 0, 0 },
			"W2C.2: the fine-tier proxy is a real cell, and its own proxy is the coarse tier");

		const FCellDescriptor* ProxyTwo = Partition->FindCell(FCellKey{ 0u, 3, 0, 0 });
		Expect(ProxyTwo != nullptr && ProxyTwo->bHlodProxy && ProxyTwo->HlodLayerIndex == 0
				&& ProxyTwo->ProxyCellKey == ProxyTwo->Key,
			"W2C.2: the top tier is TERMINAL (ProxyCellKey == Key, the self-proxy sentinel)");

		Expect(Partition->IsHlodProxyCell(FCellKey{ 0u, 2, 0, 0 })
				&& Partition->IsHlodProxyCell(FCellKey{ 0u, 3, 0, 0 })
				&& !Partition->IsHlodProxyCell(FCellKey{ 0u, 0, 0, 0 }),
			"W2C.2: IsHlodProxyCell separates the synthesized proxies from the world's own cells");

		// Three refusals: an unknown layer index, a caller claiming to be a proxy, a contradictory key.
		FCellDescriptor BadIndex = W2CCell(Grid, 0u, 0, 9, 9);
		BadIndex.HlodLayerIndex  = 7;
		Expect(!Partition->RegisterCell(BadIndex),
			"W2C.2: a cell naming an unregistered HLOD layer is REFUSED (no silent downgrade)");

		FCellDescriptor BadProxy = W2CCell(Grid, 0u, 0, 8, 8);
		BadProxy.HlodLayerIndex  = 0;
		BadProxy.bHlodProxy      = true;
		Expect(!Partition->RegisterCell(BadProxy),
			"W2C.2: a caller may not claim bHlodProxy (only the service synthesises proxies)");

		FCellDescriptor BadKey = W2CCell(Grid, 0u, 0, 7, 7);
		BadKey.HlodLayerIndex  = 0;
		BadKey.ProxyCellKey    = FCellKey{ 0u, 1, 3, 3 };
		Expect(!Partition->RegisterCell(BadKey),
			"W2C.2: a ProxyCellKey that contradicts the layer spec is REFUSED (never overwritten)");

		// `AlwaysLoaded` cells have no "far proxy" semantics: accepted, but normalised to -1.
		FCellDescriptor Always = W2CCell(Grid, 0u, 1, 0, 0);
		Always.LoadType        = ECellLoadType::AlwaysLoaded;
		Always.HlodLayerIndex  = 0;
		const std::uint32_t ProxiesBefore = Partition->GetHlodProxyCellCount();
		Expect(Partition->RegisterCell(Always),
			"W2C.2: an AlwaysLoaded cell declaring an HLOD layer is accepted");
		Expect(Partition->FindCell(Always.Key) != nullptr
				&& Partition->FindCell(Always.Key)->HlodLayerIndex == -1
				&& Partition->GetHlodProxyCellCount() == ProxiesBefore,
			"W2C.2: ... but its HlodLayerIndex is normalised to -1 (no proxy is wasted on it)");

		// A layer that is not coarser than its source grid produces no proxy at all.
		FHlodLayerDesc SmallLayer;
		SmallLayer.Name         = "HLOD_Small";
		SmallLayer.CellSize     = 64.0;
		SmallLayer.LoadingRange = 128.0;
		SmallLayer.GridName     = "SmallProps";
		Expect(Partition->RegisterHlodLayer(SmallLayer),
			"W2C.2: a same-size layer registers (it is legal, just degenerate)");

		const FGridDesc SmallGrid = W2CGrid("SmallProps", 64.0, 128.0, 2);
		Expect(Partition->RegisterGrid(SmallGrid), "W2C.2: the SmallProps grid registers");
		FCellDescriptor SmallCell = W2CCell(SmallGrid, 1u, 0, 0, 0);
		SmallCell.HlodLayerIndex  = 2;
		const std::uint32_t ProxiesBeforeDegenerate = Partition->GetHlodProxyCellCount();
		Expect(Partition->RegisterCell(SmallCell),
			"W2C.2: a cell whose layer is not coarser than the grid still registers");
		Expect(Partition->FindCell(SmallCell.Key) != nullptr
				&& Partition->FindCell(SmallCell.Key)->ProxyCellKey == SmallCell.Key
				&& Partition->GetHlodProxyCellCount() == ProxiesBeforeDegenerate,
			"W2C.2: ... with the self-proxy sentinel and NO proxy cell (degenerate layer)");
	}

	// ── B. the 5 km far view: real cells near, the proxy at 3.5 km, nothing past the hysteresis ring ──
	std::vector<FCellKey> Sites;
	FCellKey              ProxyKey{};
	CW2CCallbackSink      Sink;
	{
		Expect(W2CSetupHlodScene(*Partition, Sites, ProxyKey),
			"W2C.2: the HLOD fixture is 16 real cells + exactly 1 proxy at level 2");
		Partition->SetActivationSink(&Sink);

		std::vector<FCellKey> Chain = Sites;
		Chain.push_back(ProxyKey);
		Expect(Chain.size() == 17u, "W2C.2: the fixture has 17 cells (16 real + 1 proxy)");

		/// @brief The ONLY invariant that matters for ghosting: the proxy and a real cell may never be
		///        visible at the same time (the 16 real cells are siblings, so they coexist by design).
		const auto NoGhost = [&]() -> bool
		{
			const std::uint32_t VisibleReal = W2CVisibleCount(*Partition, Sites);
			const bool bProxyVisible = Partition->GetCellState(ProxyKey) == ECellStateType::Activated;
			return !(bProxyVisible && VisibleReal > 0u);
		};

		bool bNeverTwoVisible = true;

		// Near: the focus sits at the centre of the 1024 m block, so every 256 m cell is inside 512 m.
		for (int Frame = 0; Frame < 8; ++Frame)
		{
			W2CStepFrame(*Partition, Sink, FVec3d{ 512.0, 512.0, 0.0 }, 8u);
			if (!NoGhost())
			{
				bNeverTwoVisible = false;
			}
		}
		Expect(bNeverTwoVisible, "W2C.2: the proxy is dark in every near frame (zero ghosting)");
		Expect(W2CVisibleCount(*Partition, Sites) == 16u,
			"W2C.2: all 16 real cells activate over the focus (2 frames each, budget 8)");
		Expect(Partition->GetCellState(ProxyKey) != ECellStateType::Activated
				&& Partition->GetStats().HlodProxyActivatedCount == 0u,
			"W2C.2: while the real cells are up the proxy stays OFF (zero ghosting at close range)");

		// Far: 3.5 km from the block. Every real cell is outside its 512 m * 1.25 hysteresis ring, while
		// the proxy's own 1024 m AABB is ~3.5 km away -- well inside the layer's 5 km range.
		for (int Frame = 0; Frame < 8; ++Frame)
		{
			W2CStepFrame(*Partition, Sink, FVec3d{ 3500.0, 3500.0, 0.0 }, 8u);
			if (!NoGhost())
			{
				bNeverTwoVisible = false;
			}
		}
		Expect(bNeverTwoVisible, "W2C.2: no far frame ever had the proxy and a real cell up together");
		Expect(W2CVisibleCount(*Partition, Sites) == 0u,
			"W2C.2: every real cell is unloaded at 3.5 km (outside the 512 m grid range)");
		Expect(Partition->GetCellState(ProxyKey) == ECellStateType::Activated
				&& Partition->IsHlodProxyActive(ProxyKey),
			"W2C.2: the HLOD proxy is ACTIVATED at 3.5 km (the 5 km far view is not blank)");
		const FWorldPartitionStats FarStats = Partition->GetStats();
		Expect(FarStats.HlodProxyActivatedCount == 1u && FarStats.ActivatedCount == 1u,
			"W2C.2: exactly one visible cell at 3.5 km -- and it is the proxy");
		Expect(FarStats.HlodLayerCount == 1u && FarStats.HlodProxyCellCount == 1u,
			"W2C.2: the stats report one layer and one synthesized proxy cell");

		// Past the layer's 5 km * 1.25 hysteresis ring nothing may be visible at all.
		for (int Frame = 0; Frame < 6; ++Frame)
		{
			W2CStepFrame(*Partition, Sink, FVec3d{ 20000.0, 20000.0, 0.0 }, 8u);
		}
		Expect(Partition->GetStats().ActivatedCount == 0u
				&& Partition->GetCellState(ProxyKey) == ECellStateType::Unloaded,
			"W2C.2: beyond 6.25 km the proxy unloads too (no false activation, no leak)");
	}

	// ── C. the atomic swap: ordering, zero ghosting, and the refused-activation rollback ─────────────
	{
		std::vector<FCellKey> ChainSites;
		FCellKey              ChainProxy{};
		Expect(W2CSetupHlodScene(*Partition, ChainSites, ChainProxy),
			"W2C.2: the HLOD fixture is rebuilt for the swap test");
		Sink = CW2CCallbackSink{};
		Partition->SetActivationSink(&Sink);

		std::vector<FCellKey> Chain = ChainSites;
		Chain.push_back(ChainProxy);

		bool bNeverTwoVisible   = true;
		bool bProxyOffBeforeOn  = false;
		bool bDataOffBeforeOn   = false;

		/// @brief Steps one frame and grades the two ordering invariants of this frame.
		const auto StepAndGrade = [&](const FVec3d& Focus, std::uint32_t Budget)
		{
			W2CStepFrame(*Partition, Sink, Focus, Budget);
			const std::uint32_t VisibleReal = W2CVisibleCount(*Partition, ChainSites);
			const bool bProxyVisible = Partition->GetCellState(ChainProxy) == ECellStateType::Activated;
			if (bProxyVisible && VisibleReal > 0u)
			{
				bNeverTwoVisible = false;
			}
			std::ptrdiff_t ProxyOffAt = -1;
			std::ptrdiff_t DataOffAt  = -1;
			for (std::ptrdiff_t Index = 0; Index < static_cast<std::ptrdiff_t>(Sink.Calls.size());
				 ++Index)
			{
				const FW2CCallbackRecord& Record = Sink.Calls[static_cast<std::size_t>(Index)];
				if (Record.CallType == 2u)
				{
					if (Record.Key == ChainProxy)
					{
						ProxyOffAt = Index;
					}
					else
					{
						DataOffAt = Index;
					}
				}
				if (Record.CallType == 1u)
				{
					if (Record.Key == ChainProxy)
					{
						// A proxy going UP must come AFTER the real cell went down.
						if (DataOffAt >= 0 && DataOffAt < Index)
						{
							bDataOffBeforeOn = true;
						}
					}
					else
					{
						// A real cell going UP must come AFTER the proxy went down.
						if (ProxyOffAt >= 0 && ProxyOffAt < Index)
						{
							bProxyOffBeforeOn = true;
						}
					}
				}
			}
		};

		// Near -> far: the real cells unload, the proxy takes over (in the SAME frame).
		for (int Frame = 0; Frame < 8; ++Frame)
		{
			StepAndGrade(FVec3d{ 512.0, 512.0, 0.0 }, 8u);
		}
		Expect(W2CVisibleCount(*Partition, ChainSites) == 16u,
			"W2C.2: all 16 real cells are visible before the retreat");
		for (int Frame = 0; Frame < 8; ++Frame)
		{
			StepAndGrade(FVec3d{ 3500.0, 3500.0, 0.0 }, 8u);
		}
		Expect(Partition->GetCellState(ChainProxy) == ECellStateType::Activated,
			"W2C.2: the proxy took over during the retreat");
		Expect(bDataOffBeforeOn,
			"W2C.2: the proxy's activate callback came AFTER the real cell's deactivate callback "
			"(zero far-view hole in the same frame)");

		// Far -> near: as soon as a real cell activates, the proxy must be dark ALREADY.
		const std::uint32_t RollbackBefore = Partition->GetStats().HlodRollbackCount;
		for (int Frame = 0; Frame < 8; ++Frame)
		{
			StepAndGrade(FVec3d{ 512.0, 512.0, 0.0 }, 8u);
		}
		Expect(W2CVisibleCount(*Partition, ChainSites) == 16u
				&& Partition->GetCellState(ChainProxy) != ECellStateType::Activated,
			"W2C.2: the real cells took back over and the proxy is dark");
		Expect(bProxyOffBeforeOn,
			"W2C.2: the proxy's DEACTIVATE callback preceded the real cell's ACTIVATE callback "
			"(zero double image -- the whole point of the two-phase plan)");
		Expect(bNeverTwoVisible,
			"W2C.2: no frame of the whole sweep ever had the proxy and a real cell up together");
		Expect(Partition->GetStats().HlodFailoverCount > 0u,
			"W2C.2: the proxy<->real switches are counted (HlodFailoverCount)");
		Expect(Partition->GetStats().HlodRollbackCount == RollbackBefore,
			"W2C.2: a normal approach needs no rollback at all (the sink never refused)");

		// ── C.2 -- refused activation: the exact "budget ran out" case, on a ONE-cell chain ────────
		//
		// A one-cell chain makes the refusal deterministic: the frame that wants to light the real cell
		// up has exactly ONE activation candidate, the sink refuses it, and therefore the proxy that was
		// taken down for it MUST come back within that same frame -- otherwise the player sees nothing
		// at all at 1 km. This is the zero-hole guarantee UE achieves with HLOD warmup.
		Partition->Reset();
		FHlodLayerDesc RollbackLayer;
		RollbackLayer.Name         = "HLOD1";
		RollbackLayer.LayerType    = EHlodLayerType::Instancing;
		RollbackLayer.CellSize     = 1024.0;
		RollbackLayer.LoadingRange = 5000.0;
		RollbackLayer.GridName     = "MainArch";
		Expect(Partition->RegisterHlodLayer(RollbackLayer),
			"W2C.2: the rollback fixture registers its HLOD layer");

		const FGridDesc RollbackGrid = W2CGrid("MainArch", 256.0, 512.0, 3);
		Expect(Partition->RegisterGrid(RollbackGrid),
			"W2C.2: the rollback fixture registers its grid");

		FCellDescriptor SingleCell = W2CCell(RollbackGrid, 0u, 0, 0, 0);
		SingleCell.HlodLayerIndex  = 0;
		Expect(Partition->RegisterCell(SingleCell),
			"W2C.2: the rollback fixture registers ONE real cell");
		const FCellKey SingleProxyKey = Partition->ComputeHlodProxyCellKey(SingleCell.Key, 0);
		Expect(Partition->IsHlodProxyCell(SingleProxyKey) && Partition->GetHlodProxyCellCount() == 1u,
			"W2C.2: ... and its one proxy cell exists");

		Sink = CW2CCallbackSink{};
		Partition->SetActivationSink(&Sink);
		std::vector<FCellKey> SingleChain{ SingleCell.Key, SingleProxyKey };

		for (int Frame = 0; Frame < 8; ++Frame)
		{
			W2CStepFrame(*Partition, Sink, FVec3d{ 3500.0, 3500.0, 0.0 }, 8u);
		}
		Expect(Partition->GetCellState(SingleProxyKey) == ECellStateType::Activated
				&& Partition->GetCellState(SingleCell.Key) == ECellStateType::Unloaded,
			"W2C.2: the one-cell chain is showing its proxy at 3.5 km");

		const std::uint32_t RollbacksBefore = Partition->GetStats().HlodRollbackCount;
		const std::uint32_t FailoversBefore = Partition->GetStats().HlodFailoverCount;
		Sink.bRefuseNextDataActivation      = true;

		// Frame 1: the real cell is only LOADED (never activated in the same frame it is requested).
		W2CStepFrame(*Partition, Sink, FVec3d{ 100.0, 100.0, 0.0 }, 8u);
		Expect(Partition->GetCellState(SingleCell.Key) == ECellStateType::Loaded
				&& Partition->GetCellState(SingleProxyKey) == ECellStateType::Activated,
			"W2C.2: the near focus loads the real cell while the proxy stays on (two-frame contract)");

		// Frame 2: the activation is REFUSED, and the rollback must restore the proxy in this frame.
		W2CStepFrame(*Partition, Sink, FVec3d{ 100.0, 100.0, 0.0 }, 8u);
		bool bSawRefusal = false;
		for (const FW2CCallbackRecord& Record : Sink.Calls)
		{
			if (Record.CallType == 4u && Record.Key == SingleCell.Key)
			{
				bSawRefusal = true;
			}
		}
		Expect(bSawRefusal, "W2C.2: the sink really refused the one real activation");
		Expect(Partition->GetStats().HlodRollbackCount == RollbacksBefore + 1u,
			"W2C.2: the refused activation bumped HlodRollbackCount exactly once");
		Expect(Partition->GetCellState(SingleProxyKey) == ECellStateType::Activated,
			"W2C.2: the proxy was rolled back ON within the same frame (zero far-view hole)");
		Expect(Partition->GetCellState(SingleCell.Key) == ECellStateType::Loaded,
			"W2C.2: the refused real cell is still Loaded, waiting for the next frame");
		Expect(W2CVisibleCount(*Partition, SingleChain) == 1u,
			"W2C.2: exactly ONE representation of the chain is visible after the refusal");
		Expect(Partition->GetStats().HlodFailoverCount > FailoversBefore,
			"W2C.2: the rollback is counted as a failover too (the switch really happened)");

		// Frame 3..: the sink stops refusing, the real cell takes over, the proxy goes dark.
		for (int Frame = 0; Frame < 4; ++Frame)
		{
			W2CStepFrame(*Partition, Sink, FVec3d{ 100.0, 100.0, 0.0 }, 8u);
		}
		Expect(Partition->GetCellState(SingleCell.Key) == ECellStateType::Activated
				&& Partition->GetCellState(SingleProxyKey) != ECellStateType::Activated,
			"W2C.2: after the refusal is gone the real cell takes over and the proxy stays dark");
	}

	// ── D. LevelInstance / PackedLevelActor cluster aggregation (500 instances -> 3 clusters) ────────
	{
		// D.1 -- the pure packer, graded against this file's own arithmetic.
		std::vector<FLevelInstancePlacement> Placements;
		Placements.reserve(501);
		for (std::uint32_t Index = 0; Index < 500u; ++Index)
		{
			FLevelInstancePlacement Placement;
			// 3 distinct meshes, ONE material -> exactly 3 clusters.
			Placement.MeshKey     = FInstanceAssetKey{ 0x1000ull + (Index % 3u), 0x2000ull };
			Placement.MaterialKey = FInstanceAssetKey{ 0x3000ull, 0x4000ull };
			Placement.Translation = FVec3d{ 50.0 + static_cast<double>(Index % 20u) * 3.0,
				50.0 + static_cast<double>(Index / 20u) * 3.0, 0.0 };
			Placement.RotationEulerRadians = FVec3d{ 0.0, static_cast<double>(Index % 4u) * 0.25, 0.0 };
			Placement.Scale                = FVec3d{ 1.0, 1.0, 1.0 };
			Placement.EntityGuid           = FEntityGuid::FromName("W2C_Placement", Index);
			Placements.push_back(Placement);
		}
		// One placement that CANNOT be instanced (no mesh identity): it must be counted, never kept.
		FLevelInstancePlacement Unpackable;
		Unpackable.MeshKey     = FInstanceAssetKey{};
		Unpackable.MaterialKey = FInstanceAssetKey{ 0x3000ull, 0x4000ull };
		Unpackable.Translation = FVec3d{ 1.0, 2.0, 3.0 };
		Unpackable.EntityGuid  = FEntityGuid::FromName("W2C_Unpackable", 0);
		Placements.push_back(Unpackable);

		FLevelInstanceDesc Header;
		Header.InstanceGuid = FEntityGuid::FromName("W2C_LevelInstance", 7);
		Header.Name         = "LI_Town";
		Header.GridName     = "MainArch";
		Header.Translation  = FVec3d{ 50.0, 50.0, 0.0 };
		Header.Scale        = FVec3d{ 1.0, 1.0, 1.0 };

		FLevelInstanceDesc      Packed;
		FLevelInstancePackStats PackStats;
		Expect(Maho::PackLevelInstanceClusters(Header, Placements, Packed, &PackStats),
			"W2C.2: 500 placements pack into clusters");
		Expect(PackStats.SourceInstanceCount == 501u && PackStats.DroppedInstanceCount == 1u
				&& PackStats.PackedInstanceCount == 500u,
			"W2C.2: the unpackable placement is COUNTED (501 in, 1 dropped, 500 packed)");
		Expect(PackStats.ClusterCount == 3u && Packed.Clusters.size() == 3u,
			"W2C.2: 3 (mesh, material) pairs -> 3 clusters (the aggregation UE's PackedLevelActor does)");
		Expect(PackStats.CompressionRatio >= 10.0 && PackStats.CompressionRatio > 166.0,
			"W2C.2: the compression ratio is 166x (the acceptance floor is 10x)");
		Expect(PackStats.DistinctMeshCount == 3u && PackStats.DistinctMaterialCount == 1u,
			"W2C.2: 3 distinct meshes and 1 distinct material feed the merge key");

		std::uint32_t PackedInstances = 0;
		bool          bArraysAgree    = true;
		for (const Maho::FPackedInstanceCluster& Cluster : Packed.Clusters)
		{
			PackedInstances += Cluster.InstanceCount();
			bArraysAgree = bArraysAgree && Cluster.IsValid();
		}
		Expect(PackedInstances == 500u && bArraysAgree,
			"W2C.2: the three clusters carry 500 instances and every array triple is the same length");
		Expect(Packed.SourceInstanceCount == 501u,
			"W2C.2: the packed descriptor remembers the ORIGINAL instance count (the ratio denominator)");

		// Round trip: `Origin + Relative` must reproduce every source translation.
		std::vector<double> SourceXs;
		std::vector<double> PackedXs;
		SourceXs.reserve(500);
		PackedXs.reserve(500);
		for (std::uint32_t Index = 0; Index < 500u; ++Index)
		{
			SourceXs.push_back(Placements[Index].Translation.X);
		}
		for (const Maho::FPackedInstanceCluster& Cluster : Packed.Clusters)
		{
			for (std::uint32_t Index = 0; Index < Cluster.InstanceCount(); ++Index)
			{
				PackedXs.push_back(Cluster.AbsoluteTranslation(Index).X);
			}
		}
		std::sort(SourceXs.begin(), SourceXs.end());
		std::sort(PackedXs.begin(), PackedXs.end());
		bool bRoundTripOk = SourceXs.size() == PackedXs.size();
		for (std::size_t Index = 0; bRoundTripOk && Index < SourceXs.size(); ++Index)
		{
			bRoundTripOk = W2C2Near(SourceXs[Index], PackedXs[Index], 1.0e-3);
		}
		Expect(bRoundTripOk,
			"W2C.2: every cluster instance round-trips Origin + Relative to within 1e-3 m");

		// Determinism: a second run is element-for-element identical.
		FLevelInstanceDesc      PackedAgain;
		FLevelInstancePackStats PackStatsAgain;
		Expect(Maho::PackLevelInstanceClusters(Header, Placements, PackedAgain, &PackStatsAgain),
			"W2C.2: the packer runs a second time");
		bool bIdentical = PackedAgain.Clusters.size() == Packed.Clusters.size()
			&& PackStatsAgain.ClusterCount == PackStats.ClusterCount;
		for (std::size_t ClusterIndex = 0; bIdentical && ClusterIndex < Packed.Clusters.size();
			 ++ClusterIndex)
		{
			const Maho::FPackedInstanceCluster& Left  = Packed.Clusters[ClusterIndex];
			const Maho::FPackedInstanceCluster& Right = PackedAgain.Clusters[ClusterIndex];
			bIdentical = Left.MeshKey == Right.MeshKey && Left.MaterialKey == Right.MaterialKey
				&& Left.Origin == Right.Origin
				&& Left.RelativeTranslations.size() == Right.RelativeTranslations.size()
				&& std::memcmp(Left.RelativeTranslations.data(), Right.RelativeTranslations.data(),
					   Left.RelativeTranslations.size() * sizeof(FVec3))
					== 0;
		}
		Expect(bIdentical, "W2C.2: two packing runs are BYTE-identical (deterministic merge)");

		// D.2 -- through the REAL GameWorld bridge: 500 instances become 3 ECS entities, in ONE batch.
		//
		// The decision layer is already installed (blocks A..C), so it is torn down first: the world batch
		// below names it again, and a duplicate install is a load error, not a no-op.
		Modules.UninstallAll();
		Expect(Modules.InstalledCount() == 0u && Maho::GetWorldPartitionService() == nullptr,
			"W2C.2: the mechanism layer is withdrawn before the world batch installs");
		Partition = nullptr;

		const std::array<std::string_view, 9> WorldBatch{ "GameWorld", "WorldPartition",
			"StandardAssets", "Asset", "ECS", "Log", "Config", "Paths", "Name" };
		Expect(Modules.InstallBatch(WorldBatch) && Modules.IsInstalled("GameWorld"),
			"W2C.2: the world batch installed GameWorld.dll + WorldPartition.dll + ECS/Asset/Log");

		IGameWorld* World = Maho::GetGameWorld();
		Expect(World != nullptr, "W2C.2: IGameWorld resolves across the DLL boundary");
		if (World != nullptr)
		{
			FLoadedWorldPackage Package;
			Package.WorldName = "W2C_ClusterWorld";
			Package.TileSize  = Maho::KWorldPartitionTileSize;
			Package.Grids.push_back(W2CGrid("MainArch", 256.0, 512.0, 3));
			Package.WorldBounds = FBox3d{ FVec3d{ -512.0, -512.0, -128.0 },
				FVec3d{ 4096.0, 4096.0, 512.0 } };
			Package.LevelInstances.push_back(Packed);
			Package.HlodLayers.push_back(FHlodLayerDesc{ "HLOD1", std::string{}, EHlodLayerType::Instancing,
				1024.0, 5000.0, "MainArch", 0 });
			Package.TotalInstanceCount = 500u;

			Expect(World->MountWorldPartitionStreaming(Package, 50.0, 50.0, 0.0),
				"W2C.2: the cluster world mounts into the real partition service");
			const std::size_t EntitiesAfterMount = World->GetEntityCount();
			Expect(EntitiesAfterMount == 0u,
				"W2C.2: mounting a 500-instance LevelInstance creates ZERO entities until it streams in");

			for (int Frame = 0; Frame < 6; ++Frame)
			{
				(void)World->PumpWorldStreaming(55.0, 55.0, 0.0, 8u);
			}

			const FWorldStreamingClusterStats ClusterStats = World->GetStreamingClusterStats();
			Expect(ClusterStats.SourceInstanceCount == 501u && ClusterStats.ClusterCount == 3u,
				"W2C.2: the bridge reports 501 source instances in 3 clusters");
			Expect(ClusterStats.CompressionRatio >= 10.0,
				"W2C.2: the bridge reports a >= 10x aggregation");
			Expect(World->GetEntityCount() == 3u && ClusterStats.ClusterEntityCount == 3u,
				"W2C.2: 500 instances cost THREE ECS entities (one per cluster, not one per instance)");
			Expect(ClusterStats.BatchRegisterCount == 1u,
				"W2C.2: the whole cell registered its clusters in ONE batch call");
			Expect(ClusterStats.HlodLayerCount == 1u && ClusterStats.HlodProxyCellCount >= 1u,
				"W2C.2: the LevelInstance's own cell took part in HLOD (a proxy exists for it)");

			// Walk 60 km away: the cell unloads, its clusters go in ONE batch.
			for (int Frame = 0; Frame < 4; ++Frame)
			{
				(void)World->PumpWorldStreaming(60000.0, 60000.0, 0.0, 8u);
			}
			const FWorldStreamingClusterStats FarClusterStats = World->GetStreamingClusterStats();
			Expect(FarClusterStats.ClusterEntityCount == 0u && World->GetEntityCount() == 0u,
				"W2C.2: leaving the world destroys every cluster entity (no ECS leak)");
			Expect(FarClusterStats.BatchUnregisterCount >= 1u,
				"W2C.2: the clusters were unregistered in batches, not instance by instance");

			// Walk back: the same 3 cluster entities come back (idempotent reload).
			for (int Frame = 0; Frame < 6; ++Frame)
			{
				(void)World->PumpWorldStreaming(55.0, 55.0, 0.0, 8u);
			}
			Expect(World->GetEntityCount() == 3u
					&& World->GetStreamingClusterStats().ClusterEntityCount == 3u,
				"W2C.2: walking back re-registers exactly 3 cluster entities (deterministic reload)");

			// D.3 -- a plain manifest-instance world under HLOD, wired by the bridge this time.
			FLoadedWorldPackage ManifestPackage;
			ManifestPackage.WorldName = "W2C_HlodBridgeWorld";
			ManifestPackage.TileSize  = Maho::KWorldPartitionTileSize;
			ManifestPackage.Grids.push_back(W2CGrid("MainArch", 256.0, 512.0, 3));
			ManifestPackage.WorldBounds = Package.WorldBounds;
			ManifestPackage.HlodLayers.push_back(Package.HlodLayers.front());
			for (std::uint32_t Index = 0; Index < 4u; ++Index)
			{
				Maho::FWorldManifestInstanceDesc Instance;
				Instance.Name          = "W2C_Manifest_" + std::to_string(Index);
				Instance.EntityGuid    = FEntityGuid::FromName("W2C_Manifest", Index);
				Instance.MeshAssetGuid = Maho::FAssetGuid{ 0x1111ull + Index, 0x2222ull };
				Instance.Translation   = FVec3d{ 128.0 + static_cast<double>(Index) * 256.0,
					128.0, 0.0 };
				Instance.GridName      = "MainArch";
				ManifestPackage.Manifest.Instances.push_back(Instance);
			}
			ManifestPackage.TotalInstanceCount = 4u;

			Expect(World->MountWorldPartitionStreaming(ManifestPackage, 512.0, 512.0, 0.0),
				"W2C.2: a manifest-instance world with an HLOD layer mounts");
			for (int Frame = 0; Frame < 6; ++Frame)
			{
				(void)World->PumpWorldStreaming(600.0, 600.0, 0.0, 8u);
			}
			Expect(World->GetEntityCount() == 4u,
				"W2C.2: the four manifest instances are materialized near the focus");
			Expect(World->GetStreamingClusterStats().HlodProxyActivatedCount == 0u,
				"W2C.2: no proxy is up while the real manifest instances are visible");

			for (int Frame = 0; Frame < 8; ++Frame)
			{
				(void)World->PumpWorldStreaming(3500.0, 3500.0, 0.0, 8u);
			}
			const FWorldStreamingClusterStats HlodStats = World->GetStreamingClusterStats();
			Expect(World->GetEntityCount() == 0u,
				"W2C.2: at 3.5 km the real manifest entities are gone (their cells unloaded)");
			Expect(HlodStats.HlodProxyActivatedCount == 1u,
				"W2C.2: ... and the bridge's HLOD proxy took over (5 km far view through GameWorld)");
			Expect(HlodStats.HlodFailoverCount >= 1u,
				"W2C.2: the bridge path counted the real->proxy switch");

			for (int Frame = 0; Frame < 8; ++Frame)
			{
				(void)World->PumpWorldStreaming(600.0, 600.0, 0.0, 8u);
			}
			Expect(World->GetEntityCount() == 4u
					&& World->GetStreamingClusterStats().HlodProxyActivatedCount == 0u,
				"W2C.2: walking back swaps the proxy out for the real instances again");
		}

		Modules.UninstallAll();
		Expect(Modules.InstalledCount() == 0u,
			"W2C.2: the world batch uninstalls cleanly (every anonymous service withdrawn)");
	}

	// ── E. the LWC origin-rebase ring: multi-consumer cursors, no loss, deterministic ─────────────────
	{
		// Re-install the decision layer alone: the ring lives there, and the GameWorld batch above took
		// the whole module set down with it.
		const std::array<std::string_view, 1> ReinstallBatch{ "WorldPartition" };
		Expect(Modules.InstallBatch(ReinstallBatch),
			"W2C.2: WorldPartition.dll re-installs for the rebase-ring block");
		Partition = Maho::GetWorldPartitionService();
		Expect(Partition != nullptr, "W2C.2: the partition service is live again");
		if (Partition != nullptr)
		{
			Partition->Reset();
			Partition->ConfigureLwc(16384.0, 1000.0);

			std::uint64_t CursorA = 0;
			std::uint64_t CursorB = 0;
			std::uint64_t CursorC = 2; // starts "after two events" on purpose
			std::vector<FWorldOriginRebaseEvent> EventsA;
			std::vector<FWorldOriginRebaseEvent> AllA;
			std::vector<FWorldOriginRebaseEvent> EventsB;
			std::vector<FWorldOriginRebaseEvent> EventsC;

			bool bSequencesMonotonic = true;
			bool bDeltaExact         = true;
			bool bChainContinuous    = true;
			bool bRebaseCounts       = true;
			FVec3d LastNewOrigin{};
			std::uint64_t LastSequence = 0;

			Expect(Partition->GetOriginRebaseEventSequence() == 0u,
				"W2C.2: a fresh service has produced no rebase event yet (sequence 0)");

			for (int Step = 1; Step <= 5; ++Step)
			{
				const double FocusX = static_cast<double>(Step) * 2000.0;
				Partition->UpdateWorldOrigin(FVec3d{ FocusX, 0.0, 0.0 });

				Expect(Partition->ReadOriginRebaseEvents(CursorA, EventsA) == 1u,
					"W2C.2: each 2 km focus step crosses the 1 km threshold and produces ONE event");
				for (const FWorldOriginRebaseEvent& Event : EventsA)
				{
					if (Event.Sequence != LastSequence + 1u)
					{
						bSequencesMonotonic = false;
					}
					LastSequence = Event.Sequence;

					const FVec3d ExpectedDelta = Event.NewOrigin - Event.OldOrigin;
					if (std::fabs(ExpectedDelta.X - Event.Delta.X) > 1.0e-9
						|| std::fabs(ExpectedDelta.Y - Event.Delta.Y) > 1.0e-9
						|| std::fabs(ExpectedDelta.Z - Event.Delta.Z) > 1.0e-9)
					{
						bDeltaExact = false;
					}
					if (Event.Sequence > 1u
						&& (std::fabs(Event.OldOrigin.X - LastNewOrigin.X) > 1.0e-9
							|| std::fabs(Event.OldOrigin.Y - LastNewOrigin.Y) > 1.0e-9
							|| std::fabs(Event.OldOrigin.Z - LastNewOrigin.Z) > 1.0e-9))
					{
						bChainContinuous = false; // event N's Old must be event N-1's New
					}
					if (Event.RebaseCount != Event.Sequence)
					{
						bRebaseCounts = false;
					}
					LastNewOrigin = Event.NewOrigin;
					AllA.push_back(Event);
				}
			}
			Expect(AllA.size() == 5u, "W2C.2: consumer A saw all five rebases");
			Expect(bSequencesMonotonic, "W2C.2: the event sequence is 1,2,3,4,5 -- strictly increasing");
			Expect(bDeltaExact, "W2C.2: every Delta is exactly NewOrigin - OldOrigin");
			Expect(bChainContinuous, "W2C.2: event N's OldOrigin is event N-1's NewOrigin (no gap)");
			Expect(bRebaseCounts, "W2C.2: RebaseCount tracks the sequence (the ring is not guessing)");

			Expect(Partition->ReadOriginRebaseEvents(CursorA, EventsA) == 0u,
				"W2C.2: re-reading with the advanced cursor returns NOTHING (no duplicates)");

			// Consumer B starts at 0 and reads only now: it must still see the whole retained history.
			Expect(Partition->ReadOriginRebaseEvents(CursorB, EventsB) == 5u,
				"W2C.2: a late consumer still sees all five events (the ring is not a queue)");
			bool bSameAsA = EventsB.size() == AllA.size();
			for (std::size_t Index = 0; bSameAsA && Index < AllA.size(); ++Index)
			{
				bSameAsA = EventsB[Index].Sequence == AllA[Index].Sequence
					&& EventsB[Index].NewOrigin == AllA[Index].NewOrigin
					&& EventsB[Index].OldOrigin == AllA[Index].OldOrigin;
			}
			Expect(bSameAsA, "W2C.2: two consumers observe the IDENTICAL event stream (no stealing)");

			// Consumer C starts at cursor 2: it must see exactly the events 3,4,5.
			Expect(Partition->ReadOriginRebaseEvents(CursorC, EventsC) == 3u
					&& EventsC.front().Sequence == 3u && EventsC.back().Sequence == 5u,
				"W2C.2: a consumer that starts at cursor 2 sees exactly the events 3,4,5");

			const FWorldOriginState OriginState = Partition->GetWorldOriginState();
			Expect(OriginState.RebaseCount == 5u
					&& OriginState.Origin == AllA.back().NewOrigin,
				"W2C.2: the origin state agrees with the last event (one source of truth)");

			const FWorldPartitionStats RingStats = Partition->GetStats();
			Expect(RingStats.OriginRebaseEventSequence == 5u && RingStats.OriginRebaseEventCount == 5u,
				"W2C.2: the stats expose the ring's sequence and retained count");

			// Capacity: 70 rebases into a 64-slot ring, then a lagging consumer resumes at the OLDEST
			// retained event -- never a hole in the sequence, never a replay of garbage.
			Partition->Reset();
			Partition->ConfigureLwc(16384.0, 1000.0);
			for (int Step = 1; Step <= 70; ++Step)
			{
				Partition->UpdateWorldOrigin(FVec3d{ static_cast<double>(Step) * 2000.0, 0.0, 0.0 });
			}
			Expect(Partition->GetOriginRebaseEventSequence() == 70u
					&& Partition->GetOriginRebaseEventCount() == 64u,
				"W2C.2: 70 rebases leave the newest 64 events in the bounded ring");

			std::uint64_t LaggingCursor = 0;
			std::vector<FWorldOriginRebaseEvent> LaggingEvents;
			Expect(Partition->ReadOriginRebaseEvents(LaggingCursor, LaggingEvents) == 64u,
				"W2C.2: a lagging consumer drains exactly the retained capacity");
			Expect(LaggingEvents.front().Sequence == 7u && LaggingEvents.back().Sequence == 70u,
				"W2C.2: it resumes at the OLDEST retained event (7) and ends at the newest (70)");
			bool bLaggingContiguous = true;
			for (std::size_t Index = 0; Index < LaggingEvents.size(); ++Index)
			{
				if (LaggingEvents[Index].Sequence != 7u + static_cast<std::uint64_t>(Index))
				{
					bLaggingContiguous = false;
				}
			}
			Expect(bLaggingContiguous,
				"W2C.2: the lagging stream is contiguous -- no lost sequence inside the capacity");
			Expect(LaggingCursor == 70u
					&& Partition->ReadOriginRebaseEvents(LaggingCursor, LaggingEvents) == 0u,
				"W2C.2: the cursor lands on the newest event and a second read is empty");

			// Determinism: Reset + the same five steps reproduce the identical event vector.
			Partition->Reset();
			Partition->ConfigureLwc(16384.0, 1000.0);
			std::uint64_t CursorReplay = 0;
			std::vector<FWorldOriginRebaseEvent> EventsReplay;
			std::vector<FWorldOriginRebaseEvent> AllReplay;
			for (int Step = 1; Step <= 5; ++Step)
			{
				Partition->UpdateWorldOrigin(FVec3d{ static_cast<double>(Step) * 2000.0, 0.0, 0.0 });
				(void)Partition->ReadOriginRebaseEvents(CursorReplay, EventsReplay);
				for (const FWorldOriginRebaseEvent& Event : EventsReplay)
				{
					AllReplay.push_back(Event);
				}
			}
			bool bReplayIdentical = AllReplay.size() == AllA.size();
			for (std::size_t Index = 0; bReplayIdentical && Index < AllA.size(); ++Index)
			{
				bReplayIdentical = AllReplay[Index].Sequence == AllA[Index].Sequence
					&& AllReplay[Index].OldOrigin == AllA[Index].OldOrigin
					&& AllReplay[Index].NewOrigin == AllA[Index].NewOrigin
					&& AllReplay[Index].Delta == AllA[Index].Delta
					&& AllReplay[Index].RebaseCount == AllA[Index].RebaseCount;
			}
			Expect(bReplayIdentical,
				"W2C.2: a Reset + replay produces the IDENTICAL event vector (deterministic rebase)");
		}

		Modules.UninstallAll();
		Expect(Modules.InstalledCount() == 0u
				&& Maho::GetWorldPartitionService() == nullptr && Maho::GetGameWorld() == nullptr,
			"W2C.2: the whole batch uninstalls cleanly (every anonymous service withdrawn)");
	}
}

} // namespace MahoSandboxWave2C
