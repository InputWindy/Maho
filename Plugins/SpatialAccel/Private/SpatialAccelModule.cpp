/// @file
/// @brief Anonymous `SpatialAccel.dll`: the pure spatial-acceleration mechanism behind `ISpatialAccelService`.
///
/// Structure (why it is shaped this way):
///   - **The module is a THIN ADAPTER.** Every builder and every query lives in `BvhBuilder.h` as a pure
///     function over value types, so the algorithms are unit-testable through the same header the plugin
///     installs and the service only forwards to them. There is no cached tree, no lock and no state a
///     query could observe: a caller owns its `FSpatialBvh` (a value) and this plugin owns nothing but
///     the small ledger below.
///   - **The GPU ledger is the only state.** `UploadBvhToGpu` reuses a buffer that is already large
///     enough, so the ledger maps a live handle to the bytes it was created with. A generation bump (a
///     destroyed handle recycled by the RHI) makes the key miss, which is exactly the behaviour we want:
///     a stale entry can never make the plugin believe a fresh buffer is big enough.
///   - **No device at Startup.** The plugin installs in a CLI / server process with no RHI at all, which
///     is why the upload pair takes the device as an argument instead of resolving `GetRHI()` itself.
#include "BvhBuilder.h"

#include <Core/Module/Module.h>
#include <Log/ILog.h>

#include <cstddef>
#include <cstdint>
#include <span>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace Maho::SpatialAccel
{

namespace
{

/// @brief The byte size of one `FSpatialBvhNode` (`static_assert`ed in the public header).
inline constexpr std::uint64_t KNodeBytes = sizeof(FSpatialBvhNode);

/// @brief The byte size of one primitive index.
inline constexpr std::uint64_t KPrimBytes = sizeof(std::uint32_t);

/// @brief Packs a live RHI handle into a ledger key (`Index | Generation << 32`).
[[nodiscard]] std::uint64_t MakeHandleKey(FRHIBufferHandle Handle) noexcept
{
	return static_cast<std::uint64_t>(Handle.Index)
		| (static_cast<std::uint64_t>(Handle.Generation) << 32u);
}

} // namespace

/// @brief The anonymous `SpatialAccel` module: `IModule` + `ISpatialAccelService`.
class FSpatialAccelModule final
	: public Maho::IModule
	, public Maho::ISpatialAccelService
{
public:
	// ── IModule ───────────────────────────────────────────────────────────────────────────────
	bool Startup(Maho::FModuleContext& Context) override;
	void Shutdown(Maho::FModuleContext& Context) override;

	// ── ISpatialAccelService: builders ────────────────────────────────────────────────────────
	bool BuildStaticBvh(std::span<const FSpatialAabb> Bounds, FSpatialBvh& OutBvh) override;
	bool BuildDynamicLBVH(std::span<const FSpatialAabb> Bounds, FSpatialBvh& OutBvh) override;
	bool RefitBvh(FSpatialBvh& Bvh) override;
	bool RefitBvh(FSpatialBvh& Bvh, std::span<const FSpatialAabb> UpdatedPrimBounds) override;

	// ── ISpatialAccelService: queries ─────────────────────────────────────────────────────────
	bool QueryRay(const FSpatialBvh& Bvh, const FSpatialRay& Ray, FSpatialHit& OutHit) const override;
	bool QueryFrustum(const FSpatialBvh& Bvh, std::span<const FVec4> Planes,
		std::vector<std::uint32_t>& OutPrimitiveIds, FSpatialQueryStats* OutStats) const override;
	bool QuerySphere(const FSpatialBvh& Bvh, const FVec3& Center, float Radius,
		std::vector<std::uint32_t>& OutPrimitiveIds, FSpatialQueryStats* OutStats) const override;

	// ── ISpatialAccelService: GPU ─────────────────────────────────────────────────────────────
	bool UploadBvhToGpu(IRHI& Device, const FSpatialBvh& Bvh, FRHIBufferHandle& InOutNodeBuffer,
		FRHIBufferHandle& InOutPrimBuffer) override;
	void DestroyGpuBvh(IRHI& Device, FRHIBufferHandle& NodeBuffer, FRHIBufferHandle& PrimBuffer) override;

private:
	/// @brief Creates (or re-creates) one `Storage | TransferDst` device buffer for `Bytes`.
	[[nodiscard]] bool EnsureBuffer(IRHI& Device, std::uint64_t Bytes, std::string_view DebugName,
		FRHIBufferHandle& InOutBuffer);

	/// @brief The bytes a live handle was created with (`0` when the ledger has no entry).
	[[nodiscard]] std::uint64_t GetBufferBytes(FRHIBufferHandle Buffer) const noexcept;

	/// @brief Destroys one handle (when valid) and drops its ledger entry.
	void ReleaseBuffer(IRHI& Device, FRHIBufferHandle& Buffer);

	/// @brief Live GPU buffer handle -> the bytes it was created with (see the file header).
	std::unordered_map<std::uint64_t, std::uint64_t> GpuBufferBytes;
};

// ── IModule ──────────────────────────────────────────────────────────────────────────────────────

bool FSpatialAccelModule::Startup(Maho::FModuleContext& Context)
{
	if (Maho::GetSpatialAccel() != nullptr)
	{
		MAHO_LOG_ERROR("SpatialAccel",
			"an ISpatialAccelService is already registered; refusing a second instance");
		return false;
	}
	if (!Context.Services.Register<Maho::ISpatialAccelService>(this))
	{
		MAHO_LOG_ERROR("SpatialAccel", "the ISpatialAccelService slot was rejected by the service registry");
		return false;
	}
	MAHO_LOG_INFO("SpatialAccel",
		"spatial acceleration installed (64 B BVH2: 16-bin SAH / Morton LBVH / in-place refit + exact "
		"ray, frustum and sphere queries)");
	return true;
}

void FSpatialAccelModule::Shutdown(Maho::FModuleContext& Context)
{
	(void)Context.Services.Unregister<Maho::ISpatialAccelService>(this);
	// Every buffer this plugin created is the CALLER's to destroy (`DestroyGpuBvh`); the ledger is only a
	// cache, so dropping it here cannot leak a device object -- and it must not try to destroy one, since
	// the device may already be gone (the plugin outlives nothing).
	GpuBufferBytes.clear();
	MAHO_LOG_INFO("SpatialAccel", "shut down");
}

// ── Builders / queries: straight forwarding to the pure functions ───────────────────────────────

bool FSpatialAccelModule::BuildStaticBvh(std::span<const FSpatialAabb> Bounds, FSpatialBvh& OutBvh)
{
	return Detail::BuildStaticBvh(Bounds, OutBvh);
}

bool FSpatialAccelModule::BuildDynamicLBVH(std::span<const FSpatialAabb> Bounds, FSpatialBvh& OutBvh)
{
	return Detail::BuildDynamicLbvh(Bounds, OutBvh);
}

bool FSpatialAccelModule::RefitBvh(FSpatialBvh& Bvh)
{
	return Detail::RefitBvh(Bvh);
}

bool FSpatialAccelModule::RefitBvh(FSpatialBvh& Bvh, std::span<const FSpatialAabb> UpdatedPrimBounds)
{
	return Detail::RefitBvh(Bvh, UpdatedPrimBounds);
}

bool FSpatialAccelModule::QueryRay(const FSpatialBvh& Bvh, const FSpatialRay& Ray,
	FSpatialHit& OutHit) const
{
	return Detail::QueryRay(Bvh, Ray, OutHit);
}

bool FSpatialAccelModule::QueryFrustum(const FSpatialBvh& Bvh, std::span<const FVec4> Planes,
	std::vector<std::uint32_t>& OutPrimitiveIds, FSpatialQueryStats* OutStats) const
{
	return Detail::QueryFrustum(Bvh, Planes, OutPrimitiveIds, OutStats);
}

bool FSpatialAccelModule::QuerySphere(const FSpatialBvh& Bvh, const FVec3& Center, float Radius,
	std::vector<std::uint32_t>& OutPrimitiveIds, FSpatialQueryStats* OutStats) const
{
	return Detail::QuerySphere(Bvh, Center, Radius, OutPrimitiveIds, OutStats);
}

// ── GPU upload ──────────────────────────────────────────────────────────────────────────────────

std::uint64_t FSpatialAccelModule::GetBufferBytes(FRHIBufferHandle Buffer) const noexcept
{
	if (!Buffer.IsValid())
	{
		return 0;
	}
	const auto Found = GpuBufferBytes.find(MakeHandleKey(Buffer));
	return (Found != GpuBufferBytes.end()) ? Found->second : 0;
}

bool FSpatialAccelModule::EnsureBuffer(IRHI& Device, std::uint64_t Bytes, std::string_view DebugName,
	FRHIBufferHandle& InOutBuffer)
{
	if (InOutBuffer.IsValid() && GetBufferBytes(InOutBuffer) >= Bytes)
	{
		return true;
	}
	ReleaseBuffer(Device, InOutBuffer);

	FRHIBufferDesc Desc{};
	Desc.SizeBytes = Bytes;
	Desc.Usage     = ERHIBufferUsage::Storage | ERHIBufferUsage::TransferDst;
	Desc.Memory    = ERHIMemoryUsage::GpuOnly;
	Desc.DebugName = DebugName;
	InOutBuffer    = Device.CreateBuffer(Desc);
	if (!InOutBuffer.IsValid())
	{
		MAHO_LOG_ERROR("SpatialAccel", "device buffer creation failed ({} bytes)", Bytes);
		return false;
	}
	GpuBufferBytes[MakeHandleKey(InOutBuffer)] = Bytes;
	return true;
}

void FSpatialAccelModule::ReleaseBuffer(IRHI& Device, FRHIBufferHandle& Buffer)
{
	if (!Buffer.IsValid())
	{
		Buffer = {};
		return;
	}
	GpuBufferBytes.erase(MakeHandleKey(Buffer));
	Device.DestroyBuffer(Buffer);
	Buffer = {};
}

bool FSpatialAccelModule::UploadBvhToGpu(IRHI& Device, const FSpatialBvh& Bvh,
	FRHIBufferHandle& InOutNodeBuffer, FRHIBufferHandle& InOutPrimBuffer)
{
	if (Bvh.Nodes.empty() || Bvh.PrimIndices.empty())
	{
		return false;
	}
	const std::uint64_t NodeBytes = KNodeBytes * Bvh.Nodes.size();
	const std::uint64_t PrimBytes = KPrimBytes * Bvh.PrimIndices.size();

	if (!EnsureBuffer(Device, NodeBytes, "SpatialAccel.BvhNodes", InOutNodeBuffer))
	{
		return false;
	}
	if (!EnsureBuffer(Device, PrimBytes, "SpatialAccel.BvhPrims", InOutPrimBuffer))
	{
		return false;
	}

	const auto NodeSpan = std::span<const FSpatialBvhNode>(Bvh.Nodes.data(), Bvh.Nodes.size());
	if (!Device.UploadBuffer(InOutNodeBuffer, std::as_bytes(NodeSpan)))
	{
		MAHO_LOG_ERROR("SpatialAccel", "the {} -byte node upload failed", NodeBytes);
		return false;
	}
	const auto PrimSpan = std::span<const std::uint32_t>(Bvh.PrimIndices.data(), Bvh.PrimIndices.size());
	if (!Device.UploadBuffer(InOutPrimBuffer, std::as_bytes(PrimSpan)))
	{
		MAHO_LOG_ERROR("SpatialAccel", "the {} -byte primitive upload failed", PrimBytes);
		return false;
	}
	return true;
}

void FSpatialAccelModule::DestroyGpuBvh(IRHI& Device, FRHIBufferHandle& NodeBuffer,
	FRHIBufferHandle& PrimBuffer)
{
	ReleaseBuffer(Device, NodeBuffer);
	ReleaseBuffer(Device, PrimBuffer);
}

} // namespace Maho::SpatialAccel

/// @brief The plugin's runtime dependencies: NONE. It speaks only to the header-only service registry and
///        to whatever `IRHI` the caller hands the upload pair, so it installs first in a CLI process.
static constexpr const char* KSpatialAccelDependencies[] = { nullptr };

MAHO_IMPLEMENT_MODULE(Maho::SpatialAccel::FSpatialAccelModule, "SpatialAccel", KSpatialAccelDependencies)
