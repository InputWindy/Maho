/// TEX8 addressing and feedback. See docs/ue_distill/VirtualTextureGpu.md.
#pragma once

#include <PageStreaming/PageTransfer.h>
#include <TextureGpu/TextureResidencyTypes.h>

#include <array>
#include <functional>
#include <string>

namespace Maho::TextureGpu
{
/// Four persistent buffers, atlas, upload and readback. Include reset,
/// map, count and compact. Consumer passes have their own declarations.
[[nodiscard]] inline constexpr FRDGPlan ResidencyPlan(bool Bootstrap,bool HasProbes=false)
{
	return {6u+Bootstrap,1,6u+Bootstrap+HasProbes};
}

/// Diagnostic input. Explicit LOD when Gradients == 0. Otherwise Lod is a
/// bias on the continuous (unwrapped UV) gradient estimate. 1..16 taps.
struct FProbe
{
	U32 Resource{}, Layer{};
	U64 Generation{};
	float U{}, V{}, Lod{}, Threshold = 0.5f;
	float DuDx{}, DvDx{}, DuDy{}, DvDy{};
	U32 Gradients{}, Anisotropy = 1;
};

struct FLevelSample
{
	U32 Requested{}, Page{}, Mip{}, Slot{};
	U64 SlotGeneration{};
	U32 X{}, Y{}; // physical location of the first of four bilinear taps
	std::array<U32,4> Taps{}; // 00,10,01,11. R in low byte.
	std::array<float,4> Rgba{};
};

struct FTextureSample
{
	std::array<float,4> Rgba{}; // average of all trilinear evaluations
	float Lod{};
	U32 Passed{}, Count{}, Levels{};
	FLevelSample Fine, Coarse; // first anisotropic tap. Coarse zero if integer LOD.
};

struct FMapping
{
	U32 Resource{}, Page{}, Slot{};
	U64 SlotGeneration{};
};

struct FTextureResult
{
	U64 Snapshot{};
	U32 View{}, Attempted{}, Consumed{}, Overflow{}, Fault{}, PageLimit{};
	std::vector<FFeedback> Feedback;
	std::vector<FTextureSample> Samples;
	// Optional inspection. Tight RGBA8 atlas. Only mapped rectangles are defined.
	std::vector<FMapping> Mappings;
	std::vector<std::byte> Pool;
	U32 Width{}, Height{}, Columns{}, SlotWidth{}, SlotHeight{};
	std::array<U32,3> Arguments{};
};

struct FTextureFrame
{
	U64 Snapshot{}, ContentRevision{}, UploadedBytes{}, ReadbackBytes{};
	U32 View{};
	FRDGBufferHandle Table, Feedback;
	FRDGTextureHandle Pool;
	PageStreaming::FTransferTicket Upload, Readback;
};

/// Called synchronously between publication and compaction. Add graphics-queue
/// passes using this graph only. Read Table (binding 18) and Pool (binding 4)
/// in ShaderRead. Declare Feedback (binding 19) as StorageReadWrite. Use
/// texture_sample with this snapshot and each resource's registration generation.
/// A false return rejects the entire graph including all page changes.
using FTexturePasses = std::function<bool(IRDGBuilder&,const FTextureFrame&)>;

class ITextureResidency
{
public:
	virtual ~ITextureResidency() = default;

	/// MaxChanges must cover all pinned pages. MaxProbes == 0 disables diagnostics.
	[[nodiscard]] virtual bool Initialize(std::span<const FStreamResource> Resources,
		U32 Slots,U32 MaxChanges,U32 MaxProbes,std::string& Error,U32 MaxFeedbackPages = UINT32_MAX) = 0;

	/// Supply all and only pinned mappings on the first frame. Empty data
	/// unmaps a page. Never overwrite an in-use or unretired slot.
	[[nodiscard]] virtual bool Record(IRDGBuilder& Graph,std::size_t FrameSlot,
		std::span<const FPageChange> Changes,std::span<const FProbe> Probes,bool Inspect,
		FTextureFrame& Out,std::string& Error,U32 View = 0,const FTexturePasses& Consumers = {}) = 0;

	/// Join the submit task and poll frame completion externally. Consume
	/// rejects truncated feedback and releases the lane even on overflow.
	[[nodiscard]] virtual bool Ready(const FTextureFrame& Frame) const = 0;
	[[nodiscard]] virtual bool Consume(const FTextureFrame& Frame,FTextureResult& Out,std::string& Error) = 0;
	[[nodiscard]] virtual bool Close() = 0;
};

/// Bump the service token when changing any shared record or vtable.
class ITextureGpuV1
{
public:
	virtual ~ITextureGpuV1() = default;
	[[nodiscard]] virtual std::unique_ptr<ITextureResidency> CreateResidency() = 0;
};
using ITextureGpu = ITextureGpuV1;
} // namespace Maho::TextureGpu
