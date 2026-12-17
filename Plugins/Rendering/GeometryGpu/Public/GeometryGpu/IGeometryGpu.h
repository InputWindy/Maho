/// Device-side GPAG addressing. See docs/ue_distill/GeometryGpuFetch.md.
/// All byte streams are little endian, offsets below count 32-bit words.
#pragma once

#include <RHI/IRHI.h>

#include <array>
#include <memory>
#include <string>

namespace Maho::GeometryGpu
{
using U32 = std::uint32_t;
using U64 = std::uint64_t;

struct FGeneration
{
	U32 Lo{}, Hi{};
	constexpr FGeneration(U64 Value = 0) : Lo(static_cast<U32>(Value)), Hi(static_cast<U32>(Value >> 32)) {}
	bool operator==(const FGeneration&) const = default;
};

/// Shader bindings 13..15. Directory contains concatenated immutable GPAG metadata,
/// Table contains header, resource records, owner records and page mappings.
/// Pool holds raw GPG1 bytes in 64 KiB slots. No handle is serialized on disk.
struct FTableHeader
{
	U32 Version = 1;
	FGeneration Snapshot;
	U32 Resources{};
	U32 OwnersOffset{}, Slots{};
	U32 Reserved[2]{};
};

struct FResource
{
	FGeneration Generation;
	U32 DirectoryOffset{}, DirectoryWords{};
	U32 MappingsOffset{}, Pages{};
	U32 Reserved[2]{};
};

struct FOwner
{
	U32 Resource = UINT32_MAX;
	FGeneration ResourceGeneration;
	U32 Page = UINT32_MAX;
	FGeneration SlotGeneration;
	U32 Reserved[2]{};
};

struct FMapping
{
	U32 Slot = UINT32_MAX;
	FGeneration SlotGeneration;
	U32 Bytes{}, Clusters{}, Ready{};
};

static_assert(std::endian::native == std::endian::little);
static_assert(sizeof(FTableHeader)==32 && sizeof(FResource)==32 && sizeof(FOwner)==32 && sizeof(FMapping)==24);

/// Diagnostic GPU pass. A window is a range of authenticated raw pages,
/// independent of which clusters are visible in any one cut. Constants
/// respect Vulkan's guaranteed maxStorageBufferRange and dispatch limits.
inline constexpr U32 KStorageLimit = 128u << 20;
inline constexpr U32 KPageBytes = 65536;
inline constexpr U32 KHeaderWords = 16;
inline constexpr U32 KRecordWords = 8 + 8 + 256*31 + 128*6 + 128*9;
inline constexpr U32 KMaxRecords = (KStorageLimit / 4 - KHeaderWords) / KRecordWords;
static_assert(KMaxRecords < 65535 && KStorageLimit/KPageBytes < 65535);

struct FScan
{
	U32 Resource{};
	FGeneration Generation;
	FGeneration Snapshot;
	U32 FirstPage{}, PageCount{}, Capacity{};
};

struct FWindow
{
	std::span<const std::byte> Directory;
	std::span<const std::byte> Table;
	std::span<const std::byte> Pool;
	FScan Scan;
};

/// Read back the exact SSBO and indirect arguments. Header words 0..9 are
/// attempted, accepted, overflow, decoded, faults, first fault code, task,
/// page, cluster and column. Per-record task and result headers occupy
/// eight words each. Payload = vertices, faces, triangle corner positions.
struct FReadback
{
	std::array<std::string,3> ProgramKeys;
	U64 Submitted{}, Completed{}, UploadedBytes{}, CopiedBytes{};
	std::array<U32,3> Arguments{};
	std::vector<U32> Stream;

	[[nodiscard]] std::span<const U32> Record(U32 Index) const noexcept
	{
		if (Stream.size() < KHeaderWords || Index >= (Stream.size()-KHeaderWords) / KRecordWords) return {};
		return std::span(Stream).subspan(KHeaderWords + Index*KRecordWords,KRecordWords);
	}
};

class IGeometryResidency;

/// The service registry interns the compiler spelling of this class across DLLs.
/// Bump it for any vtable or shared record layout change, including residency.
class IGeometryGpuV2
{
public:
	virtual ~IGeometryGpuV2() = default;

	[[nodiscard]] virtual std::unique_ptr<IGeometryResidency> CreateResidency() = 0;

	/// Exclusive headless diagnostic host only. The caller owns the device
	/// and Render PSO cache. Waits for the actual submitted epoch, copies
	/// back and compares input SSBOs. Faults/overflow return false with
	/// evidence, never a partially successful stream.
	[[nodiscard]] virtual bool Inspect(const FWindow& Input, FReadback& Out, std::string& Error) = 0;
};
using IGeometryGpu = IGeometryGpuV2;
} // namespace Maho::GeometryGpu
