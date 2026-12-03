/// @file
/// @brief One-way immutable snapshot channel from the game world (`World.dll`) to the renderer
///        (`Render.dll` / `MeshFeature.dll`): `FRenderPrimitive` / `FRenderCamera` /
///        `FRenderSceneSnapshot` + the `ISceneMirror` service interface.
/// @note This replaces the legacy mutable `PrimitiveRegistry` + multicast delegates. The producer
///       builds a brand-new snapshot every frame and publishes it by `shared_ptr<const T>`; the
///       consumer only ever reads an immutable value, so no locking or `Delegate` is needed.
/// @warning The snapshot's control block and `std::vector` storage live in the publishing module's
///          heap. Every consumer MUST drop its `shared_ptr` BEFORE that module is unloaded (the
///          `FModuleManager` uninstall cascade does exactly that when consumers depend on it).
#pragma once

#include <Core/Module/ServiceRegistry.h>
#include <Core/Task/Access.h>
#include <Math/IMath.h>
#include <RHI/IRHI.h>

#include <cstdint>
#include <memory>
#include <type_traits>
#include <vector>

namespace Maho
{

/// @brief One drawable primitive, already fully baked on the game side (POD, memcpy-friendly).
struct FRenderPrimitive
{
	/// @brief World-space model matrix (64 bytes), precomputed by `World` — the renderer never walks ECS.
	FMat4 ObjectMatrix = FMat4::Identity();

	/// @brief Linear RGBA base colour.
	FVec4 BaseColor = FVec4{ 1.0f, 1.0f, 1.0f, 1.0f };

	/// @brief Built-in mesh id (`0` = Cube, mapped to a renderer-side built-in mesh).
	std::uint32_t MeshId = 0;

	/// @brief Source `FEntity::Index` for debugging / picking (0 is a legal index).
	std::uint32_t EntityIndex = 0;

	/// @brief Feature-defined flags (e.g. `bVisible` derived masks).
	std::uint32_t Flags = 0;

	/// @brief Optional 2D albedo map (invalid == "use the 1x1 white fallback texture").
	/// @note A value handle, not a pointer: the primitive stays trivially copyable and safe to publish
	///       through the immutable snapshot channel of a DIFFERENT module.
	FRHITextureHandle AlbedoTexture{};

	/// @brief Explicit trailing padding: keeps the struct a clean 104 bytes (a multiple of 8).
	std::uint32_t Padding = 0;
};

static_assert(std::is_trivially_copyable_v<FRenderPrimitive>, "FRenderPrimitive must be POD");

/// @brief Camera pose + optical parameters for one frame.
/// @note There is deliberately NO `Aspect` field: aspect ratio belongs to the render target and is
///       computed by the renderer from the current RT extent (editor viewports may be any shape).
struct FRenderCamera
{
	/// @brief Right-handed view matrix (world -> view), precomputed via `FMat4::LookAt`.
	FMat4 ViewMatrix = FMat4::Identity();

	/// @brief World-space eye position (renderer uses it for specular / distance work).
	FVec3 Position = FVec3{ 0.0f, 0.0f, 5.0f };

	/// @brief Vertical field of view in radians.
	float FovYRadians = 60.0f * KDegToRad;

	/// @brief Near clip distance.
	float NearZ = 0.1f;

	/// @brief Far clip distance.
	float FarZ = 500.0f;
};

static_assert(std::is_trivially_copyable_v<FRenderCamera>, "FRenderCamera must be POD");

/// @brief Immutable per-frame scene snapshot.
struct FRenderSceneSnapshot
{
	/// @brief Absolute monotonic frame number this snapshot was produced for.
	std::uint64_t FrameNumber = 0;

	/// @brief The frame's primary camera.
	FRenderCamera Camera{};

	/// @brief Every visible primitive, in dense component-pool order.
	std::vector<FRenderPrimitive> Primitives;
};

/// @brief Declares the snapshot channel as an immutable handoff (skips Writer -> Reader edges).
template <>
struct TAccessOrdering<FRenderSceneSnapshot, void>
{
	static constexpr EAccessOrdering Value = EAccessOrdering::Snapshot;
};

/// @brief The Game -> Render snapshot channel (implemented by `World.dll`, read by any renderer).
class ISceneMirror
{
public:
	virtual ~ISceneMirror() = default;

	/// @brief Atomically publishes an immutable snapshot; ownership transfers as `shared_ptr<const>`.
	/// @note The snapshot must never be mutated after publication. Multiple frames may be in flight,
	///       so publication is serialized on the channel itself (WAW) and readers simply take the
	///       newest published value.
	virtual void PublishSnapshot(std::shared_ptr<const FRenderSceneSnapshot> Snapshot) = 0;

	/// @brief Thread-safe read of the newest published snapshot (`nullptr` when nothing was published).
	[[nodiscard]] virtual std::shared_ptr<const FRenderSceneSnapshot> AcquireLatestSnapshot() const noexcept = 0;
};

/// @brief Anonymous cross-DLL lookup of the scene mirror channel (`nullptr` when `World` is absent).
[[nodiscard]] inline ISceneMirror* GetSceneMirror() noexcept
{
	return GetService<ISceneMirror>();
}

} // namespace Maho