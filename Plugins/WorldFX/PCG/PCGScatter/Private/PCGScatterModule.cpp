/// @file
/// @brief `PCGScatter.dll` core: the module lifecycle and the `IPCGScatterService` implementation.
///
/// Structure (why it is shaped this way):
///   - **No state at all.** The service is a pure function table: no cache, no table, no lock, so every
///     method is `const` and two threads may scatter / bake / execute a graph at the same time against
///     their own requests.
///   - **The algorithms live in three private headers** (`ScatterEngine.h` / `GraphEngine.h` /
///     `AssetBakery.h`) that this one translation unit includes: that is what keeps the DLL's import table
///     at `MahoCore.dll + CRT + KERNEL32.dll` while still letting a reviewer read the Bridson sampler, the
///     declarative graph engine and the bake chain as self-contained, dependency-free code.
///   - **Every dependency is resolved, never linked.** `NanoMesh` / `VoxelSDF` / `VFS` are probed through
///     `GetNanoMesh()` / `GetVoxelSDF()` / `GetVFS()` at call time, so the plugin installs in a cooker with
///     no device, no asset hub and no virtual file system, and answers a clean `false` when a capability it
///     needs is missing instead of failing to load.
#include "AssetBakery.h"
#include "GraphEngine.h"
#include "ScatterEngine.h"

#include <Core/Module/Module.h>

#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>

namespace Maho::PCGScatter
{

/// @brief The anonymous `PCGScatter` module: `IModule` lifecycle plus the whole `IPCGScatterService`.
///
/// The service is pure value plumbing (no cache, no table, no lock), so it installs in any batch -- it
/// declares NO runtime dependency -- and answers from any thread.
class FPCGScatterService final
	: public Maho::IModule
	, public Maho::IPCGScatterService
{
public:
	// ── IModule ───────────────────────────────────────────────────────────────────────────────
	bool Startup(Maho::FModuleContext& Context) override;
	void Shutdown(Maho::FModuleContext& Context) override;

	// ── IPCGScatterService ────────────────────────────────────────────────────────────────────
	bool SampleSurface(const FPCGScatterSurfaceView& Surface, float WorldX, float WorldZ,
		FPCGScatterSurfaceSample& OutSample) const override;
	bool ScatterWorld(const FPCGScatterWorldDesc& Desc,
		std::vector<FPCGScatterInstance>& OutInstances, FPCGScatterStats* OutStats = nullptr)
		const override;
	void AuditScatter(const FPCGScatterWorldDesc& Desc,
		std::span<const FPCGScatterInstance> Instances, FPCGScatterAudit& OutAudit) const override;
	bool BakePcgMeshToDisk(const FPCGBakeRequest& Request, FPCGBakeResult& OutResult) const override;
	bool ExecuteGraph(const FPCGGraphDesc& Graph, const FPCGScatterSurfaceView& Surface,
		FPCGGraphExecResult& OutResult) const override;
};

// ── IModule ─────────────────────────────────────────────────────────────────────────────────────

bool FPCGScatterService::Startup(Maho::FModuleContext& Context)
{
	if (Maho::GetPCGScatter() != nullptr)
	{
		MAHO_LOG_ERROR("PCGScatter", "an IPCGScatterService is already registered; refusing a second one");
		return false;
	}
	if (!Context.Services.Register<Maho::IPCGScatterService>(this))
	{
		MAHO_LOG_ERROR("PCGScatter", "the IPCGScatterService slot was rejected by the service registry");
		return false;
	}
	MAHO_LOG_INFO("PCGScatter",
		"ecology scatter + offline PCG asset bakery + declarative PCG graph installed (Bridson blue noise, "
		"topological graph engine, NanoMesh/MeshSDF bake)");
	return true;
}

void FPCGScatterService::Shutdown(Maho::FModuleContext& Context)
{
	(void)Context.Services.Unregister<Maho::IPCGScatterService>(this);
	MAHO_LOG_INFO("PCGScatter", "scatter service shut down (it owns no state to release)");
}

// ── surface sampling ────────────────────────────────────────────────────────────────────────────

bool FPCGScatterService::SampleSurface(const FPCGScatterSurfaceView& Surface, float WorldX, float WorldZ,
	FPCGScatterSurfaceSample& OutSample) const
{
	OutSample = FPCGScatterSurfaceSample{};
	if (!Surface.IsValid())
	{
		return false;
	}
	const Detail::FSurfaceSampler Sampler(Surface);
	// The public entry point uses the documented 0.5 m central-difference radius; a scatter run that wants
	// a different one carries it in `FPCGScatterWorldDesc::SlopeSampleRadius`.
	OutSample = Sampler.Sample(WorldX, WorldZ, 0.5f);
	return true;
}

// ── the scatter job ─────────────────────────────────────────────────────────────────────────────

bool FPCGScatterService::ScatterWorld(const FPCGScatterWorldDesc& Desc,
	std::vector<FPCGScatterInstance>& OutInstances, FPCGScatterStats* OutStats) const
{
	return Detail::RunScatterWorld(Desc, OutInstances, OutStats);
}

void FPCGScatterService::AuditScatter(const FPCGScatterWorldDesc& Desc,
	std::span<const FPCGScatterInstance> Instances, FPCGScatterAudit& OutAudit) const
{
	Detail::AuditScatterWorld(Desc, Instances, OutAudit);
}

// ── the offline bake ────────────────────────────────────────────────────────────────────────────

bool FPCGScatterService::BakePcgMeshToDisk(const FPCGBakeRequest& Request, FPCGBakeResult& OutResult) const
{
	return Detail::BakePcgMeshToDisk(Request, OutResult);
}

// ── the declarative PCG graph ────────────────────────────────────────────────────────────────────

bool FPCGScatterService::ExecuteGraph(const FPCGGraphDesc& Graph, const FPCGScatterSurfaceView& Surface,
	FPCGGraphExecResult& OutResult) const
{
	return Detail::ExecuteGraphImpl(Graph, Surface, OutResult);
}

} // namespace Maho::PCGScatter

// No runtime dependency: every capability this plugin needs is probed at call time, so it installs FIRST
// in any batch and works in a process that never installed Log / Platform / RHI / Render / VFS.
static constexpr const char* KPCGScatterDependencies[] = { nullptr };

MAHO_IMPLEMENT_MODULE(Maho::PCGScatter::FPCGScatterService, "PCGScatter", KPCGScatterDependencies)
