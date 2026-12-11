/// @file
/// @brief The ONE place where `Terrain` and `Physics` meet: a header-only, dependency-free conversion from
///        the terrain's pure-numeric height-field export into the physics service's collision body.
///
/// Why a separate header (and why it is header-only):
///   - `Public/Terrain/ITerrain.h` must stay free of any physics type, so `Terrain.dll` can never gain a
///     `Physics.lib` import and a consumer that only wants the height field never needs this header.
///   - `Plugins/World/Physics` must never include a terrain header either (it is the lower layer).
///   - The actual call is an ANONYMOUS probe (`Maho::GetPhysicsService()`), so a process without
///     `Physics.dll` gets `nullptr` and every helper below degrades to a safe `false` / invalid handle --
///     no link dependency, no install-order dependency, no crash.
///
/// The helpers are usable from anywhere (a host, a tool, an editor module): `Terrain.dll` itself calls
/// them through its own `RegisterHeightfieldCollision` / `SyncHeightfieldCollisionRegion` virtuals, and the
/// Sandbox gate calls them directly so the "export -> register -> query" chain is graded without relying on
/// the module's own bookkeeping.
#pragma once

#include <Physics/IPhysics.h>
#include <Terrain/ITerrain.h>

#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>

namespace Maho
{

/// @brief Converts the terrain's pure-numeric export into the physics service's value description.
///
/// The two structures describe the SAME lattice; this function is the only place that knows it:
///   - `ResolutionX` / `ResolutionZ` and the borrowed `Heights` pass straight through (the physics service
///     deep-copies them, so the terrain may keep editing its own array afterwards);
///   - `Origin`, `CellSizeX` / `CellSizeZ` and `HeightScale` pass straight through as well;
///   - `SurfaceTypeOrdinal` is mapped onto `ESurfaceType` by ORDINAL, clamped to the enum's frozen range,
///     so an out-of-range byte can never produce an invalid enumerator.
[[nodiscard]] inline FPhysicsHeightfieldDesc MakePhysicsHeightfieldDesc(
	const FTerrainHeightfieldCollisionDesc& Export) noexcept
{
	FPhysicsHeightfieldDesc Desc;
	Desc.Heights     = Export.Heights;
	Desc.ResolutionX = Export.ResolutionX;
	Desc.ResolutionZ = Export.ResolutionZ;
	Desc.Origin      = Export.Origin;
	Desc.CellSizeX   = Export.CellSizeX;
	Desc.CellSizeZ   = Export.CellSizeZ;
	Desc.HeightScale = Export.HeightScale;
	Desc.LayerMask   = Export.LayerMask;
	Desc.UserTag     = Export.UserTag;

	// `Concrete = 0` .. `Rubber = 6` is a frozen ABI order in `IPhysics.h`; clamp instead of trusting a byte.
	std::uint8_t Ordinal = Export.SurfaceTypeOrdinal;
	if (Ordinal > static_cast<std::uint8_t>(ESurfaceType::Rubber))
	{
		Ordinal = static_cast<std::uint8_t>(ESurfaceType::Concrete);
	}
	Desc.SurfaceType = static_cast<ESurfaceType>(Ordinal);
	return Desc;
}

/// @brief Registers (or re-registers) a terrain height field into an ALREADY RESOLVED physics service.
/// @return The new handle, or an invalid one when the terrain has no live field / physics rejected it.
[[nodiscard]] inline FPhysicsHeightfieldHandle RegisterTerrainHeightfieldCollision(IPhysicsService& Physics,
	const ITerrainService& Terrain, std::uint32_t LayerMask = 0xFFFFFFFFu)
{
	FTerrainHeightfieldCollisionDesc Export;
	if (!Terrain.ExportHeightfieldCollisionDesc(Export))
	{
		return FPhysicsHeightfieldHandle{};
	}
	if (LayerMask != 0xFFFFFFFFu)
	{
		Export.LayerMask = LayerMask; // an explicit mask overrides the terrain's default 0xFFFFFFFF
	}
	return Physics.AddStaticHeightfield(MakePhysicsHeightfieldDesc(Export));
}

/// @brief The anonymous-probe variant: registers into `Maho::GetPhysicsService()` when it exists.
/// @return The handle, or an invalid one when no physics service is installed or it rejected the body.
[[nodiscard]] inline FPhysicsHeightfieldHandle TryRegisterTerrainHeightfieldCollision(
	const ITerrainService& Terrain, std::uint32_t LayerMask = 0xFFFFFFFFu)
{
	IPhysicsService* Physics = GetPhysicsService();
	if (Physics == nullptr)
	{
		return FPhysicsHeightfieldHandle{};
	}
	return RegisterTerrainHeightfieldCollision(*Physics, Terrain, LayerMask);
}

/// @brief Pushes one edited texel rectangle into a registered collision body (allocation-free variant).
///
/// `Scratch` must hold at least `Rect.Width * Rect.Height` floats: a terrain edit is row-strided, while the
/// physics region update is tightly packed, so one copy is unavoidable (and it is exactly one copy).
/// @return `false` when the rectangle is empty / out of bounds, or physics rejected the region.
[[nodiscard]] inline bool SyncTerrainHeightfieldCollisionRegion(IPhysicsService& Physics,
	const ITerrainService& Terrain, FPhysicsHeightfieldHandle Handle, const FTerrainTexelRect& Rect,
	std::span<float> Scratch)
{
	if (!Handle.IsValid() || Rect.IsEmpty())
	{
		return false;
	}

	FTerrainHeightfieldCollisionDesc Export;
	if (!Terrain.ExportHeightfieldCollisionDesc(Export))
	{
		return false;
	}
	const std::uint32_t ResolutionX = Export.ResolutionX;
	const std::uint32_t ResolutionZ = Export.ResolutionZ;
	if (ResolutionX == 0u || ResolutionZ == 0u || Rect.OffsetX >= ResolutionX || Rect.OffsetZ >= ResolutionZ
		|| Rect.Width > (ResolutionX - Rect.OffsetX) || Rect.Height > (ResolutionZ - Rect.OffsetZ))
	{
		return false;
	}

	const std::size_t ValueCount = static_cast<std::size_t>(Rect.Width) * Rect.Height;
	if (Export.Heights.size() < (static_cast<std::size_t>(ResolutionX) * ResolutionZ)
		|| Scratch.size() < ValueCount)
	{
		return false;
	}

	for (std::uint32_t Row = 0; Row < Rect.Height; ++Row)
	{
		const std::size_t Source =
			(static_cast<std::size_t>(Rect.OffsetZ + Row) * ResolutionX) + Rect.OffsetX;
		const std::size_t Destination = static_cast<std::size_t>(Row) * Rect.Width;
		for (std::uint32_t Column = 0; Column < Rect.Width; ++Column)
		{
			Scratch[Destination + Column] = Export.Heights[Source + Column];
		}
	}

	// The very same `Origin` / `HeightScale` the body was created with are re-applied by
	// `UpdateStaticHeightfieldRegion`, so the round trip is an identity for the terrain's export
	// (`HeightScale == 1`, `Origin.Y == 0`) and stays consistent for any other scale as well.
	return Physics.UpdateStaticHeightfieldRegion(Handle, Rect.OffsetX, Rect.OffsetZ, Rect.Width,
		Rect.Height, std::span<const float>(Scratch.data(), ValueCount));
}

/// @brief Convenience overload that owns its staging buffer (safe to call from several edit threads).
[[nodiscard]] inline bool SyncTerrainHeightfieldCollisionRegion(IPhysicsService& Physics,
	const ITerrainService& Terrain, FPhysicsHeightfieldHandle Handle, const FTerrainTexelRect& Rect)
{
	if (!Handle.IsValid() || Rect.IsEmpty())
	{
		return false;
	}
	std::vector<float> Scratch(static_cast<std::size_t>(Rect.Width) * Rect.Height, 0.0f);
	return SyncTerrainHeightfieldCollisionRegion(Physics, Terrain, Handle, Rect,
		std::span<float>(Scratch.data(), Scratch.size()));
}

/// @brief Withdraws one collision body (a no-op for an invalid or stale handle).
[[nodiscard]] inline bool ReleaseTerrainHeightfieldCollision(IPhysicsService& Physics,
	FPhysicsHeightfieldHandle Handle) noexcept
{
	return Handle.IsValid() && Physics.RemoveStaticHeightfield(Handle);
}

} // namespace Maho
