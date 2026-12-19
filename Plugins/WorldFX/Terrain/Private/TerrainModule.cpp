/// @file
/// @brief `Terrain.dll`: the `Terrain` module (`IModule`) and its `ITerrainService`.
///
/// The module owns no GPU state and no global cache: every operation is a pure data-plane call into
/// the header-only builders, so it installs identically in a cook / server process with no device.
/// Startup registers the service under `ITerrainService`; Shutdown withdraws it.
#include <Terrain/ITerrain.h>

#include <Core/Module/Module.h>
#include <Log/ILog.h>

#include <span>
#include <string>

namespace
{

class FTerrainModule final
	: public Maho::IModule
	, public Maho::ITerrainService
{
public:
	FTerrainModule() = default;
	~FTerrainModule() override = default;
	FTerrainModule(const FTerrainModule&) = delete;
	FTerrainModule& operator=(const FTerrainModule&) = delete;

	// ── IModule ───────────────────────────────────────────────────────────────────────────────
	bool Startup(Maho::FModuleContext& Context) override;
	void Shutdown(Maho::FModuleContext& Context) override;

	// ── ITerrainService ───────────────────────────────────────────────────────────────────────
	[[nodiscard]] bool BuildTileNanite(const Maho::FTerrainTileSource& Source,
		const Maho::FTerrainBuildOptions& Options, Maho::FTerrainNaniteTile& OutTile,
		std::string* OutError = nullptr) override;

	[[nodiscard]] bool CreateWorldHeightfield(std::span<const Maho::FTerrainTileSource> Tiles,
		Maho::FTerrainWorldHeightfield& OutField, std::string* OutError = nullptr) override;

	[[nodiscard]] bool BuildRvtSplatInput(std::span<const Maho::FTerrainTileSource> Tiles,
		std::span<const Maho::FRvtLayerDesc> Layers, Maho::FRvtVolumeDesc& OutVolume,
		Maho::FRvtSplatInput& OutInput, std::string* OutError = nullptr) override;

	[[nodiscard]] bool VerifyAdjacentTileSeam(const Maho::FTerrainNaniteTile& TileA,
		Maho::ETerrainCutType CutA, const Maho::FTerrainNaniteTile& TileB,
		Maho::ETerrainCutType CutB, Maho::FTerrainSeamReport* OutReport = nullptr,
		std::string* OutError = nullptr) override;
};

bool FTerrainModule::Startup(Maho::FModuleContext& Context)
{
	if (Maho::GetTerrainService() != nullptr)
	{
		MAHO_LOG_ERROR("Terrain", "an ITerrainService is already registered; refusing a second");
		return false;
	}
	if (!Context.Services.Register<Maho::ITerrainService>(static_cast<Maho::ITerrainService*>(this)))
	{
		MAHO_LOG_ERROR("Terrain", "the ITerrainService slot was rejected by the service registry");
		return false;
	}
	MAHO_LOG_INFO("Terrain",
		"installed (Nanite terrain tile builder, co-sourced heightfield, RVT splat bridge, seam verifier)");
	return true;
}

void FTerrainModule::Shutdown(Maho::FModuleContext& Context)
{
	(void)Context.Services.Unregister<Maho::ITerrainService>(static_cast<Maho::ITerrainService*>(this));
	MAHO_LOG_INFO("Terrain", "shut down");
}

bool FTerrainModule::BuildTileNanite(const Maho::FTerrainTileSource& Source,
	const Maho::FTerrainBuildOptions& Options, Maho::FTerrainNaniteTile& OutTile,
	std::string* OutError)
{
	return Maho::BuildTerrainTileNanite(Source, Options, OutTile, OutError);
}

bool FTerrainModule::CreateWorldHeightfield(std::span<const Maho::FTerrainTileSource> Tiles,
	Maho::FTerrainWorldHeightfield& OutField, std::string* OutError)
{
	OutField = Maho::FTerrainWorldHeightfield(Tiles);
	if (!OutField.IsValid())
	{
		if (OutError != nullptr) *OutError = "terrain heightfield: no valid tile";
		return false;
	}
	if (OutError != nullptr) OutError->clear();
	return true;
}

bool FTerrainModule::BuildRvtSplatInput(std::span<const Maho::FTerrainTileSource> Tiles,
	std::span<const Maho::FRvtLayerDesc> Layers, Maho::FRvtVolumeDesc& OutVolume,
	Maho::FRvtSplatInput& OutInput, std::string* OutError)
{
	return Maho::BuildRvtSplatInputFromTiles(Tiles, Layers, OutVolume, OutInput, OutError);
}

bool FTerrainModule::VerifyAdjacentTileSeam(const Maho::FTerrainNaniteTile& TileA,
	Maho::ETerrainCutType CutA, const Maho::FTerrainNaniteTile& TileB, Maho::ETerrainCutType CutB,
	Maho::FTerrainSeamReport* OutReport, std::string* OutError)
{
	return Maho::VerifyAdjacentTileSeam(TileA, CutA, TileB, CutB, OutReport, OutError);
}

} // namespace

MAHO_IMPLEMENT_MODULE(FTerrainModule, "Terrain", nullptr)
