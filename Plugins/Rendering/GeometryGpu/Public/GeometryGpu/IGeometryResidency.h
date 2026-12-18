/// Persistent installation state is written and consumed in queue order.
/// See docs/ue_distill/GeometryGpuInstall.md. All resource and page IDs are local.
#pragma once

#include <GeometryGpu/GeometryPoolCapacity.h>
#include <GeometryGpu/GeometryResidencyTypes.h>
#include <PageStreaming/PageTransfer.h>

namespace Maho::GeometryGpu
{
/// Eight persistent buffers, upload and readback. Initialization also
/// uploads the static directory and links. Reset, residency and publish
/// each occupy one graph pass regardless of internal dispatch count.
[[nodiscard]] inline constexpr FRDGPlan ResidencyPlan(bool Bootstrap)
{
	return {10u+Bootstrap,0,5u+Bootstrap};
}

struct FGeometryAddress
{
	U32 Slot = UINT32_MAX;
	FGeneration SlotGeneration;
	U32 FirstCluster = UINT32_MAX;
};

struct FGeometryCut
{
	std::vector<U32> PageReady, Expanded, StreamingLeaf;
	std::vector<FMapping> Mappings;
	std::vector<FGeometryAddress> Addresses; // node*4+lane
};

/// Actual indirect consumer, one witness per active cluster.
struct FGeometrySample
{
	U32 Resource{}, Cluster{}, Slot{}, Vertices{}, Faces{};
	std::array<U32,6> Face{};       // face 0
	std::array<U32,9> Positions{};  // all three corners
	std::array<U32,31> Vertex{};    // first corner
};

struct FGeometryResult
{
	U64 Snapshot{};
	U32 VisitedPages{}, VisitedGroups{}, RequestedGroups{}, RequestedPages{};
	U32 Attempted{}, Consumed{}, Overflow{}, Fault{}, Valid{}, SampleLimit{}, PageLimit{};
	std::vector<FClosure> Closures; // input order including repeated requests
	std::vector<FGeometryCut> Cuts; // inspection only
	std::array<U32,3> Arguments{};
	std::vector<FGeometrySample> Samples;
};

/// Handles are for read-only use by subsequent passes in this RDG only.
/// Bind Directory/Table/Pool at 13..15, Links/State at 16..17 and check
/// installation validity using the shared GLSL accessor before traversal.
/// Old device state cannot be addressed from subsequent graphs. Readback
/// tickets retain exactly this snapshot's feedback until Consume or Close.
struct FGeometryFrame
{
	U64 Snapshot{}, ContentRevision{}, UploadedBytes{}, ReadbackBytes{};
	FRDGBufferHandle Directory, Table, Pool, Links, State;
	PageStreaming::FTransferTicket Upload, Readback;
};

class IGeometryResidency
{
public:
	virtual ~IGeometryResidency() = default;

	/// One shard, one pool view bounded by FGeometryPoolLimits. All other
	/// SSBOs remain within KStorageLimit. MaxChanges must cover the entire
	/// root prefix. Each upload lane also holds the seed buffer.
	/// MaxFeedbackPages limits unique feedback records per batch. Overflow
	/// rejects all closures, preserving successful installs. Split the demand
	/// batch or, for one demand, grow capacity at the next registration.
	[[nodiscard]] virtual bool Initialize(std::span<const FStreamResource> Resources,
		U32 Slots, U32 MaxChanges, bool EnableInspection, std::string& Error,
		U32 MaxFeedbackPages = UINT32_MAX) = 0;

	/// Call once per frame at most. First frame must map every root. A slot
	/// must be unmapped and all previous readers complete before reuse.
	/// Up to 32 demands preserve individual closure membership in a uint mask.
	/// Demands are explicit seeds, not a CPU expansion of GPAG dependencies.
	/// An empty seed list is legal. Failure rejects the entire enclosing graph.
	[[nodiscard]] virtual bool Record(IRDGBuilder& Graph, std::size_t FrameSlot,
		std::span<const FPageChange> Changes, std::span<const FDemand> Demands,
		bool Inspect, FGeometryFrame& Out, std::string& Error) = 0;

	/// Join the host submit task before using these methods. Poll the device
	/// externally. No operation here waits for the GPU. Consume releases the lane.
	[[nodiscard]] virtual bool Ready(const FGeometryFrame& Frame) const = 0;
	[[nodiscard]] virtual bool Consume(const FGeometryFrame& Frame, FGeometryResult& Out,
		std::string& Error) = 0;
	/// Call after the last submission has completed and before device shutdown.
	[[nodiscard]] virtual bool Close() = 0;
};
} // namespace Maho::GeometryGpu
