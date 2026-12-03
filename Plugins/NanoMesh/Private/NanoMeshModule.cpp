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
#include <Core/Module/Module.h>
#include <Log/ILog.h>
#include <NanoMesh/INanoMesh.h>

#include "NanoMeshBuilder.h"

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
	MAHO_LOG_INFO("NanoMesh",
		"pure-CPU Cluster-LOD DAG builder installed (Morton partition + boundary-locked QEM + monotone "
		"DAG errors)");
	return true;
}

void FNanoMeshModule::Shutdown(Maho::FModuleContext& Context)
{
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
		return false;
	}

	std::size_t ClusterTriangles = 0;
	for (const Maho::FNanoCluster& Cluster : OutAsset.Clusters)
	{
		ClusterTriangles += static_cast<std::size_t>(Cluster.IndexCount / 3u);
	}
	MAHO_LOG_INFO("NanoMesh", "built '{}': {} clusters / {} groups / {} LODs / {} cluster triangles",
		Input.DebugName, OutAsset.Clusters.size(), OutAsset.Groups.size(), OutAsset.LodCount,
		ClusterTriangles);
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