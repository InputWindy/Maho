/// @file
/// @brief The per-volume Runtime Virtual Texture session implementation.
#pragma once

#include <VirtualTexture/IRuntimeVirtualTexture.h>

#include "RvtPagePool.h"
#include "RvtShaders.h"

#include <cstdint>
#include <deque>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <unordered_set>
#include <vector>

namespace Maho::VirtualTextureDetail
{

class FRvtSession;

/// Non-owning live-session registry. The module shuts every session down before the device goes
/// away; a session's destructor unregisters itself from this registry even if the module is gone.
class FRvtSessionRegistry
{
public:
	void Add(FRvtSession* Session);
	void Remove(FRvtSession* Session);
	void ShutdownAll();

private:
	std::mutex Mutex;
	std::vector<FRvtSession*> Sessions;
};

class FRvtSession final : public IRuntimeVirtualTexture
{
public:
	explicit FRvtSession(std::shared_ptr<FRvtSessionRegistry> InRegistry);
	~FRvtSession() override;

	FRvtSession(const FRvtSession&) = delete;
	FRvtSession& operator=(const FRvtSession&) = delete;

	[[nodiscard]] bool Initialize(IRHI& Rhi, IShaderProgramLibrary& Shaders, const FRvtConfig& Config,
		const FRvtVolumeDesc& Volume, std::string* OutError = nullptr) override;
	[[nodiscard]] bool SetSplatSource(const FRvtSplatInput& Input,
		std::string* OutError = nullptr) override;
	[[nodiscard]] std::uint32_t RecordBakePendingPages(IRHICommandList& Cmd,
		std::uint32_t MaxPagesPerFrame) override;
	[[nodiscard]] bool SetSampleQueries(std::span<const FRvtGpuSampleQuery> Queries,
		std::string* OutError = nullptr) override;
	[[nodiscard]] bool RecordSampleAndFeedback(IRHICommandList& Cmd,
		std::uint32_t SampleCount = 0) override;
	void ConsumeFeedbackRequests(std::span<const std::uint32_t> PackedRequests,
		std::uint64_t FrameIndex) override;
	[[nodiscard]] bool FlushPageTableUpload(IRHICommandList& Cmd) override;
	[[nodiscard]] FRvtStats GetStats() const override;
	void Shutdown() override;

	[[nodiscard]] FRHIBufferHandle GetQueryBuffer() const override { return QueryBuffer; }
	[[nodiscard]] FRHIBufferHandle GetSampleOutputBuffer() const override { return OutputBuffer; }
	[[nodiscard]] FRHIBufferHandle GetFeedbackBuffer() const override { return FeedbackBuffer; }
	[[nodiscard]] FRHIBufferHandle GetPageTableBuffer() const override { return PageTableBuffer; }
	[[nodiscard]] FRHITextureHandle GetAtlasTexture(std::uint32_t Layer) const override;
	[[nodiscard]] std::uint32_t GetSampleCapacity() const override { return Config.SampleCapacity; }
	[[nodiscard]] std::uint32_t GetFeedbackCapacity() const override { return Config.FeedbackCapacity; }

private:
	struct FPendingBake
	{
		std::uint32_t Slot = 0;
		std::uint32_t Level = 0;
		std::uint32_t PageX = 0;
		std::uint32_t PageY = 0;
		std::uint64_t Frame = 0;
	};

	void ReleaseGpuResources();
	void ResetState();
	void RebuildCpuPageTable();
	[[nodiscard]] std::uint64_t PageKey(std::uint32_t Level, std::uint32_t PageX,
		std::uint32_t PageY) const noexcept;
	[[nodiscard]] std::uint32_t PageTableIndex(std::uint32_t Level, std::uint32_t PageX,
		std::uint32_t PageY) const noexcept;
	void SetPageTableEntry(std::uint32_t Level, std::uint32_t PageX, std::uint32_t PageY,
		std::uint32_t Packed);
	void MapNearestCoarse(std::uint32_t Level, std::uint32_t PageX, std::uint32_t PageY);
	void RemapEvictedSlot(const FRvtPagePool::FEviction& Eviction);
	void QueueBake(std::uint32_t Slot, std::uint32_t Level, std::uint32_t PageX,
		std::uint32_t PageY, std::uint64_t Frame);
	void FillBakeBlock(const FPendingBake& Pending, FRvtBakeParamBlock& Block) const;
	void FillSampleBlock(FRvtSampleParamBlock& Block) const;
	void EnsureFrameCursor();
	void EnsureAtlasState(IRHICommandList& Cmd, ERHITextureState NewState);

	std::shared_ptr<FRvtSessionRegistry> Registry;
	IRHI* RhiDevice = nullptr;
	FRvtConfig Config{};
	FRvtVolumeDesc Volume{};
	bool bInitialized = false;
	bool bSplatReady = false;
	bool bPageTableDirty = false;

	FRvtPagePool Pool;
	FRvtStats Stats{};
	std::vector<std::uint32_t> PageTable;
	std::deque<FPendingBake> PendingBakes;
	std::unordered_set<std::uint64_t> PendingKeys;

	std::uint32_t MipCount = 0;
	std::uint32_t FramesInFlight = 1;
	std::uint32_t HeightmapWidth = 0;
	std::uint32_t HeightmapHeight = 0;
	std::uint32_t LayerCount = 0;
	std::uint32_t SampleCount = 0;
	float QuadSize = 1.0f;

	std::uint64_t LastEpoch = UINT64_MAX;
	std::uint32_t FrameBakeCursor = 0;
	std::uint32_t FrameSampleCursor = 0;

	FRHIBufferHandle PageTableBuffer{};
	FRHIBufferHandle PageTableStaging{};
	FRHIBufferHandle BakeParamsBuffer{};
	FRHIBufferHandle SampleParamsBuffer{};
	FRHIBufferHandle HeightmapBuffer{};
	FRHIBufferHandle WeightmapBuffer{};
	FRHIBufferHandle LayerParamsBuffer{};
	FRHIBufferHandle QueryBuffer{};
	FRHIBufferHandle OutputBuffer{};
	FRHIBufferHandle FeedbackBuffer{};
	FRHITextureHandle Atlas[3]{};
	FRHIComputePipelineHandle BakePipeline{};
	FRHIComputePipelineHandle SamplePipeline{};
	ERHITextureState AtlasState = ERHITextureState::Undefined;
};

} // namespace Maho::VirtualTextureDetail
