/// @file
/// @brief Anonymous `NanoMesh.dll`: the pure-CPU Cluster-LOD DAG builder behind `INanoMeshService`.
///
/// Structure (why it is shaped this way):
///   - **Stateless service, per-call state.** `BuildClusterHierarchy` constructs a fresh
///     `NanoMeshBuilder::FClusterLodBuilder` on the caller's thread; the module itself holds no builder
///     state, no cache and no lock, so two threads may build two meshes concurrently and neither can
///     observe the other's partial result.
///   - **Nothing to release.** `Build` writes into the CALLER's `FNanoMeshAsset`, so unloading the DLL
///     can never free storage that the caller still owns; `Shutdown` just withdraws the service.
///   - **Zero GPU / zero platform.** No RHI, no Render, no window, no Vulkan: the import table is
///     `MahoCore.dll` + CRT + `KERNEL32.dll`, and the log macros cost zero link dependency because
///     they resolve through the (null-safe) service registry.
///   - **Determinism is a feature, not luck.** Every stage of the builder sorts by a total order
///     (Morton code + triangle index, quadric cost + vertex indices), so a cooked asset can be hashed
///     and reproduced bit for bit -- the Sandbox suite asserts exactly that by building twice.
///   - **Persistence is an OPTIONAL downstream, never a dependency.** `<NanoMesh/NanoMeshCodec.h>` gives
///     `FNanoMeshAsset` a native `.masset` codec, and `Startup` PUBLISHES that codec into the asset Hub
///     when -- and only when -- `Asset.dll` happens to be installed (`GetAssetService()` is a null-safe
///     registry lookup, not a module dependency). A process with no `Asset` at all still gets the full
///     builder, and `Shutdown` withdraws the registration in the same run so the hosted closure's code
///     never outlives this image (see the unload-order `@warning` in `Asset/IAsset.h`).
#include <Asset/IAsset.h>

#include <Core/Module/Module.h>
#include <Log/ILog.h>
#include <NanoMesh/INanoMesh.h>
#include <NanoMesh/NanoMeshCodec.h>

#include "NanoMeshBuilder.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <vector>

namespace
{

/// @brief The anonymous `NanoMesh` module: `IModule` + `INanoMeshService`.
class FNanoMeshModule final
	: public Maho::IModule
	, public Maho::INanoMeshService
{
public:
	// ── IModule ───────────────────────────────────────────────────────────────────────────────
	bool Startup(Maho::FModuleContext& Context) override;
	void Shutdown(Maho::FModuleContext& Context) override;

	// ── INanoMeshService ──────────────────────────────────────────────────────────────────────
	[[nodiscard]] bool BuildClusterHierarchy(const Maho::FNanoMeshBuildInput& Input,
		const Maho::FNanoMeshBuildOptions& Options, Maho::FNanoMeshAsset& OutAsset) const override;

	void SelectCut(const Maho::FNanoMeshAsset& Asset, float ErrorThreshold,
		std::vector<std::uint32_t>& OutClusterIndices) const override;

private:
	/// @brief `true` while this module hosts the Hub Codec registration of `"FNanoMeshAsset"`.
	///
	/// The asset Hub is OPTIONAL, so the flag -- not the presence of the service -- is what makes
	/// `Shutdown` withdraw exactly the registration `Startup` made (and nothing when it made none).
	bool bCodecRegistered = false;
};

bool FNanoMeshModule::Startup(Maho::FModuleContext& Context)
{
	if (Maho::GetNanoMesh() != nullptr)
	{
		MAHO_LOG_ERROR("NanoMesh", "an INanoMeshService is already registered; refusing a second instance");
		return false;
	}
	if (!Context.Services.Register<Maho::INanoMeshService>(this))
	{
		MAHO_LOG_ERROR("NanoMesh", "the INanoMeshService slot was rejected by the service registry");
		return false;
	}

	// ── The OPTIONAL Hub registration ─────────────────────────────────────────────────────────
	//
	// `GetAssetService()` answers `nullptr` in a process that installed no `Asset.dll`, and this module
	// deliberately does not declare `"Asset"` as a dependency: the builder must keep working in a CLI /
	// server process (the Sandbox installs `NanoMesh` ALONE and drives the whole DAG surface). When the
	// Hub IS there, publishing the codec is what makes a `.masset` loadable BY TYPE NAME -- the only
	// thing a dependency-closure `RequestLoadAsync` has -- so a guid-addressed streaming load can
	// materialize an `FNanoMeshAsset` without any call site naming the C++ type.
	//
	// The lambda that `RegisterAssetType<T>` builds lives in THIS image, which is exactly why
	// `Shutdown` must withdraw it before the module unloads.
	bCodecRegistered = false;
	if (Maho::IAssetService* Asset = Maho::GetAssetService())
	{
		bCodecRegistered = Asset->RegisterAssetType<Maho::FNanoMeshAsset>();
	}

	MAHO_LOG_INFO("NanoMesh",
		"pure-CPU Cluster-LOD DAG builder installed (Morton partition + boundary-locked QEM + monotone "
		"DAG errors); '{}' codec {}",
		Maho::TAssetCodec<Maho::FNanoMeshAsset>::KTypeName,
		bCodecRegistered ? "registered with the asset hub" : "not registered (no asset hub installed)");
	return true;
}

void FNanoMeshModule::Shutdown(Maho::FModuleContext& Context)
{
	// BEFORE the service below, and only when `Startup` really registered it: the hosted closure reaches
	// back into this module's code, so leaving it behind would be a dangling callable, not a leak.
	if (bCodecRegistered)
	{
		if (Maho::IAssetService* Asset = Maho::GetAssetService())
		{
			(void)Asset->UnregisterAssetType(Maho::TAssetCodec<Maho::FNanoMeshAsset>::KTypeName);
		}
		bCodecRegistered = false;
	}

	(void)Context.Services.Unregister<Maho::INanoMeshService>(this);
	MAHO_LOG_INFO("NanoMesh", "Cluster-LOD builder shut down (it owns no storage to release)");
}

bool FNanoMeshModule::BuildClusterHierarchy(const Maho::FNanoMeshBuildInput& Input,
	const Maho::FNanoMeshBuildOptions& Options, Maho::FNanoMeshAsset& OutAsset) const
{
	// A local builder: no member state is touched, so concurrent calls cannot interfere.
	Maho::NanoMeshBuilder::FClusterLodBuilder Builder;
	const bool bBuilt = Builder.Build(Input, Options, OutAsset);
	if (!bBuilt)
	{
		// A cancellation is NOT a silent failure: it gets its own warning, and the output is already cleared
		// by the builder so a half-built DAG can never be mistaken for a finished one.
		if (Builder.WasCancelled())
		{
			MAHO_LOG_WARN("NanoMesh", "build of '{}' CANCELLED (the output asset was cleared)",
				Input.DebugName);
		}
		return false;
	}

	std::size_t    ClusterTriangles = 0;
	std::uint64_t  LOD0Triangles    = 0;
	std::uint32_t  MaxGroupSize     = 0;
	std::uint64_t  ResidentBytes    = 0;
	for (const Maho::FNanoCluster& Cluster : OutAsset.Clusters)
	{
		ClusterTriangles += static_cast<std::size_t>(Cluster.IndexCount / 3u);
		if (Cluster.LodLevel == 0u)
		{
			LOD0Triangles += static_cast<std::uint64_t>(Cluster.IndexCount / 3u);
		}
	}
	for (const Maho::FNanoClusterGroup& Group : OutAsset.Groups)
	{
		MaxGroupSize = (std::max)(MaxGroupSize, Group.ClusterCount);
	}
	for (std::uint32_t Page = 0; Page < OutAsset.RootPageCount && Page < OutAsset.Pages.size(); ++Page)
	{
		ResidentBytes += OutAsset.Pages[Page].GpuBytes;
	}

	MAHO_LOG_INFO("NanoMesh",
		"built '{}': {} clusters / {} groups (max {} per group) / {} LODs / {} page(s){} / {} cluster "
		"triangles (LOD 0 == {} triangles) / {} resident bytes / hierarchy {} node(s) in {} level(s)",
		Input.DebugName, OutAsset.Clusters.size(), OutAsset.Groups.size(), MaxGroupSize, OutAsset.LodCount,
		OutAsset.Pages.size(), (Options.TaskSystem != nullptr) ? " [task system attached]" : " [serial]",
		ClusterTriangles, LOD0Triangles, ResidentBytes, Builder.GetHierarchyNodeCount(),
		OutAsset.HierarchyDepth);

	// W3-4 / NM-02: a node layer that could not be built is a NON-FATAL degradation, but it must never be
	// silent -- the asset keeps the flat cluster path and this warning attributes the cost regression to it.
	if (Options.bBuildHierarchy && !Builder.WasHierarchyBuilt())
	{
		MAHO_LOG_WARN("NanoMesh",
			"the 4-wide node layer of '{}' was NOT built ({} clusters / {} covered): the asset keeps the "
			"flat cluster path",
			Input.DebugName, OutAsset.Clusters.size(), Builder.GetHierarchyCoveredClusters());
	}

	// `MAHO_LOG_*` compiles to `((void)0)` in a no-logging build, so the counters above are explicitly
	// consumed here to keep `/W4` clean in that configuration too.
	(void)ClusterTriangles;
	(void)LOD0Triangles;
	(void)MaxGroupSize;
	(void)ResidentBytes;
	return true;
}

void FNanoMeshModule::SelectCut(const Maho::FNanoMeshAsset& Asset, float ErrorThreshold,
	std::vector<std::uint32_t>& OutClusterIndices) const
{
	Maho::NanoMeshBuilder::SelectCut(Asset, ErrorThreshold, OutClusterIndices);
}

} // namespace

// No runtime dependency: the builder is pure value plumbing, so it installs FIRST in any batch and
// works in a process that never installed Log (the log macros are null-service safe).
static constexpr const char* KNanoMeshDependencies[] = { nullptr };

MAHO_IMPLEMENT_MODULE(FNanoMeshModule, "NanoMesh", KNanoMeshDependencies)