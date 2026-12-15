/// @file
/// @brief Local, metre-space collision proxies and immutable query inputs.
#pragma once

#include <WorldPartition/WorldPartitionTypes.h>

#include <cstddef>
#include <cstdint>
#include <span>

namespace Maho::Simulation
{

inline constexpr std::uint32_t KCharacterChannel  = 1u << 0;
inline constexpr std::uint32_t KCameraChannel     = 1u << 1;
inline constexpr std::uint32_t KVisibilityChannel = 1u << 2;
inline constexpr std::uint32_t KTriggerChannel    = 1u << 3;
inline constexpr std::uint32_t KAllChannels       = KCharacterChannel | KCameraChannel
	| KVisibilityChannel | KTriggerChannel;

enum class ESpatialShapeType : std::uint8_t
{
	Box,
	Triangle
};

/// Stable address is the pair (Id, Part). A/B denote box minimum/maximum or the
/// first two vertices of a two-sided triangle. Never inferred from render assets.
struct FSpatialShape
{
	FEntityGuid       Id{};
	std::uint32_t     Part = 0;
	std::uint32_t     Channels = KAllChannels;
	bool              bTrigger = false;
	ESpatialShapeType Type = ESpatialShapeType::Box;
	FVec3             A{};
	FVec3             B{};
	FVec3             C{};

	[[nodiscard]] static FSpatialShape Box(FEntityGuid Owner, FVec3 Min, FVec3 Max) noexcept
	{
		return { Owner, 0, KAllChannels, false, ESpatialShapeType::Box, Min, Max, {} };
	}

	[[nodiscard]] static FSpatialShape Triangle(FEntityGuid Owner, FVec3 V0, FVec3 V1, FVec3 V2) noexcept
	{
		return { Owner, 0, KAllChannels, false, ESpatialShapeType::Triangle, V0, V1, V2 };
	}
};

/// Caller-owned and additive across queries, avoiding shared counters in read-only workers.
struct FSpatialCounters
{
	std::uint64_t NodeVisits = 0;
	std::uint64_t Candidates = 0;
	std::uint64_t ExactTests = 0;
	std::uint64_t MeshVisits = 0;
	std::uint64_t LocalNodeVisits = 0; ///< Included in NodeVisits.
};

struct FSpatialQuery
{
	FVec3         Start{};
	FVec3         End{};
	float         Radius = 0.0f;
	float         HalfSegment = 0.0f; ///< Capsule centre line from -Y to +Y, excluding caps.
	std::uint32_t Channel = KCharacterChannel;
	FEntityGuid   Ignore{};
	bool          bIncludeTriggers = false;
	std::uint64_t RequiredRevision = 0; ///< Zero accepts the current published revision.
	FSpatialCounters* Counters = nullptr;
	bool          bPenetratingOnly = false; ///< Recovery queries ignore touching contacts.
};

enum class ESpatialStatusType : std::uint8_t
{
	Valid,
	Unavailable,
	Expired,
	InvalidRequest,
	Unsupported
};

/// Normal points out of the obstacle. A penetrating start can be corrected against
/// this single shape by translating the query centre along Normal by Depth metres.
struct FSpatialHit
{
	bool bValid = false;
	bool bHit = false;
	bool bStartPenetrating = false;
	bool bTrigger = false;
	float Fraction = 1.0f; ///< Rounded for use with float positions.
	double ExactFraction = 1.0; ///< Ordering key before the identity tie-breaker.
	float Depth = 0.0f;
	FVec3 Normal{};
	FVec3 Point{};
	FEntityGuid Id{};
	std::uint32_t Part = 0;
	ESpatialStatusType StatusType = ESpatialStatusType::Unavailable;
	std::uint64_t Revision = 0;
	std::uint32_t Face = 0; ///< Index within a mesh. Direct shape hits always have face zero.
	// Optional publication provenance. Direct spatial queries leave both zero.
	std::uint32_t SourceGeneration = 0;
	std::uintptr_t SourceDomain = 0;
};

struct FSpatialKey
{
	FEntityGuid Id{};
	std::uint32_t Part = 0;

	[[nodiscard]] constexpr bool operator==(const FSpatialKey&) const noexcept = default;
	[[nodiscard]] constexpr bool operator<(const FSpatialKey& Other) const noexcept
	{
		return Id != Other.Id ? Id < Other.Id : Part < Other.Part;
	}
};

/// One current derivation per resource ID. Parameters identify the complete
/// recipe. Increment ContentRevision when changing the source or recipe.
struct FSpatialMeshKey
{
	FEntityGuid Id{};
	std::uint64_t ContentRevision = 0;
	std::uint64_t Parameters = 0;
	std::uint32_t AlgorithmVersion = 1;

	[[nodiscard]] constexpr bool operator==(const FSpatialMeshKey&) const noexcept = default;
};

struct FSpatialTriangle
{
	FVec3 A{}, B{}, C{};
};

/// Borrowed during BuildScene or ReplaceMesh. The index owns the resulting data.
struct FSpatialMesh
{
	FSpatialMeshKey Key{};
	std::span<const FSpatialTriangle> Faces;
};

/// The matrix maps from shared mesh coordinates into the same relative frame
/// as the direct primitives. One object can have multiple explicit parts.
struct FSpatialInstance
{
	FEntityGuid Id{};
	std::uint32_t Part = 0;
	FSpatialMeshKey Mesh{};
	FMat4 Transform{};
	std::uint32_t Channels = KAllChannels;
	bool bTrigger = false;
};

enum class ESpatialGeometryType : std::uint8_t
{
	Box = 1,
	Triangle = 2,
	Mesh = 4
};

} // namespace Maho::Simulation
