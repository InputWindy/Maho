/// @file
/// @brief Runtime Virtual Texture service and per-volume session interfaces (UE 5.6 RVT equivalent
///        without UObject / RDG / the material compiler).
///
/// A session owns: the GPU page table (`R32_UInt` SSBO), three physical-page atlas textures
/// (`RGBA8` BaseColor+Roughness, `RGBA8` Normal.xz+Specular+Coverage, `R32_UInt` packed 16-bit
/// WorldHeight), the splat source SSBOs, a 64-slot CPU-resident page pool and the two precompiled
/// compute pipelines (`VirtualTexture.BakePage`, `VirtualTexture.SampleAndFeedback`).
///
/// Recording order for one command list (the GPU executes commands in order, so a bake that feeds a
/// sample MUST be recorded before that sample):
///   1. `RecordBakePendingPages(Cmd, MaxPagesPerFrame)`
///   2. `FlushPageTableUpload(Cmd)`
///   3. `RecordSampleAndFeedback(Cmd)`
/// `FlushPageTableUpload` is required for the page table to reflect CPU-side allocations; the first
/// page-table image is uploaded during `Initialize`, so sampling before the first flush uses the
/// deterministic fallback instead of uninitialised memory.
#pragma once

#include <VirtualTexture/RvtMath.h>
#include <VirtualTexture/RvtTypes.h>

#include <Core/Module/ServiceRegistry.h>
#include <RHI/IRHI.h>
#include <Shader/IShaderProgramLibrary.h>

#include <cstdint>
#include <memory>
#include <span>
#include <string>

namespace Maho
{

/// One live RVT volume (the data plane for a terrain / road / decal volume).
class IRuntimeVirtualTexture
{
public:
	virtual ~IRuntimeVirtualTexture() = default;

	/// Creates every GPU resource and the two compute pipelines. `Rhi` and `Shaders` must outlive the
	/// session (the test / host keeps them for the process lifetime).
	[[nodiscard]] virtual bool Initialize(IRHI& Rhi, IShaderProgramLibrary& Shaders,
		const FRvtConfig& Config, const FRvtVolumeDesc& Volume, std::string* OutError = nullptr) = 0;

	/// Uploads the heightmap, the per-layer weightmaps and the 16-entry layer parameter table.
	[[nodiscard]] virtual bool SetSplatSource(const FRvtSplatInput& Input,
		std::string* OutError = nullptr) = 0;

	/// Records up to `MaxPagesPerFrame` pending `VirtualTexture.BakePage` dispatches. The atlas images
	/// are transitioned `ShaderRead <-> StorageWrite` around the dispatches; pages that are recorded
	/// become resident and get their page-table entries on the next `FlushPageTableUpload`.
	[[nodiscard]] virtual std::uint32_t RecordBakePendingPages(IRHICommandList& Cmd,
		std::uint32_t MaxPagesPerFrame) = 0;

	/// Uploads query records into the session's GPU query buffer (host-visible, non-blocking memcpy).
	[[nodiscard]] virtual bool SetSampleQueries(std::span<const FRvtGpuSampleQuery> Queries,
		std::string* OutError = nullptr) = 0;

	/// Resets the feedback counter, then records `VirtualTexture.SampleAndFeedback`.
	/// `SampleCount == 0` reuses the count uploaded by the last `SetSampleQueries` call.
	[[nodiscard]] virtual bool RecordSampleAndFeedback(IRHICommandList& Cmd,
		std::uint32_t SampleCount = 0) = 0;

	/// Consumes the flat feedback array (WITHOUT the leading counter word). Requests are decoded,
	/// filtered by `SpaceId`, sorted / deduplicated, LRU-touched and turned into new physical-page
	/// allocations plus page-table fallback mappings. Never blocks on the GPU.
	virtual void ConsumeFeedbackRequests(std::span<const std::uint32_t> PackedRequests,
		std::uint64_t FrameIndex) = 0;

	/// Uploads the dirty CPU page table through the `CpuToGpu` staging buffer into the GPU SSBO.
	[[nodiscard]] virtual bool FlushPageTableUpload(IRHICommandList& Cmd) = 0;

	[[nodiscard]] virtual FRvtStats GetStats() const = 0;

	/// Releases every GPU handle this session created. Idempotent; call before `IRHI::ShutdownDevice`.
	virtual void Shutdown() = 0;

	// ── Resource accessors (diagnostics / readback in tests) ─────────────────────────────────────
	[[nodiscard]] virtual FRHIBufferHandle GetQueryBuffer() const = 0;
	[[nodiscard]] virtual FRHIBufferHandle GetSampleOutputBuffer() const = 0;
	[[nodiscard]] virtual FRHIBufferHandle GetFeedbackBuffer() const = 0;
	[[nodiscard]] virtual FRHIBufferHandle GetPageTableBuffer() const = 0;
	/// `0 = BaseColor/Roughness`, `1 = Normal.xz/Specular/Coverage`, `2 = packed 16-bit WorldHeight`.
	[[nodiscard]] virtual FRHITextureHandle GetAtlasTexture(std::uint32_t Layer) const = 0;
	[[nodiscard]] virtual std::uint32_t GetSampleCapacity() const = 0;
	[[nodiscard]] virtual std::uint32_t GetFeedbackCapacity() const = 0;
};

/// The `VirtualTexture` module's service. Resolve it with `GetService<IRuntimeVirtualTextureService>()`
/// (or `GetRuntimeVirtualTextureService()`) after the module starts.
class IRuntimeVirtualTextureService
{
public:
	virtual ~IRuntimeVirtualTextureService() = default;

	/// Creates an uninitialised session; call `Initialize` once the device and shader library exist.
	[[nodiscard]] virtual std::unique_ptr<IRuntimeVirtualTexture> CreateSession() = 0;
};

/// Anonymous cross-DLL lookup of the service (`nullptr` when the module is not installed).
[[nodiscard]] inline IRuntimeVirtualTextureService* GetRuntimeVirtualTextureService() noexcept
{
	return GetService<IRuntimeVirtualTextureService>();
}

} // namespace Maho
