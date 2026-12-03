/// @file
/// @brief The standard (game-side) ECS components, deliberately OUTSIDE `World.dll`.
///
/// `World.dll` is a 100% generic Unity-DOTS-style archetype ECS: it knows no business component at
/// all, only trivially copyable POD types identified process-wide by `Maho::TypeToken<T>()`. Every
/// concrete component therefore lives here, in a pure header-only plugin, so that:
///   - `World.dll` can be linked against nothing but `Log.Interfaces`;
///   - a game / sample can register its own components without touching `World.dll`;
///   - `SceneMirror.dll` (the Game -> Render bridge) can include these component headers while still
///     importing no plugin DLL (it links only the header-only interface targets).
///
/// @note Zero-byte tag components are first-class: any empty trivially copyable struct (e.g.
///       `struct FDisabledTag {};`) is a valid component and occupies no column bytes at all.
#pragma once

#include <Asset/IAsset.h>
#include <Math/IMath.h>
#include <RHI/IRHI.h>

#include <cstdint>
#include <type_traits>

namespace Maho
{

/// @brief Renderer-side built-in mesh ids (zero asset dependencies for the samples).
/// @note The order is FROZEN: `Render`'s built-in mesh table (`BuiltinMeshes.cpp`) uploads
///       `0 = Cube`, `1 = Plane`, `2 = Sphere` in exactly this order.
enum class EBuiltinMesh : std::uint32_t
{
	Cube   = 0,
	Plane  = 1,
	Sphere = 2,
};

/// @brief Local transform (position / Euler rotation in radians / scale).
struct FTransformComponent
{
	FVec3 Position      = { 0.0f, 0.0f, 0.0f };
	FVec3 RotationEuler = { 0.0f, 0.0f, 0.0f }; // radians, XYZ
	FVec3 Scale         = { 1.0f, 1.0f, 1.0f };
};

/// @brief Linear / angular velocity in world units per second and radians per second.
struct FVelocityComponent
{
	FVec3 LinearVelocity  = { 0.0f, 0.0f, 0.0f };
	FVec3 AngularVelocity = { 0.0f, 0.0f, 0.0f };
};

/// @brief Drawable mesh instance settings (the model matrix comes from `FTransformComponent`).
struct FMeshRenderComponent
{
	std::uint32_t MeshId    = static_cast<std::uint32_t>(EBuiltinMesh::Cube);
	FVec4         BaseColor = FVec4{ 1.0f, 1.0f, 1.0f, 1.0f };
	bool          bVisible  = true;

	/// @brief Optional 2D albedo map, sampled and multiplied into `BaseColor`.
	///
	/// An INVALID handle (the default) means "no texture": the renderer substitutes its 1x1 pure white
	/// texture, so `Base * 1 == Base` and every pre-Step-3.1 scene renders exactly as before. The handle
	/// is a plain 8-byte value, which is why this struct stays `trivially copyable` (a legal chunk column).
	/// @note This is a RUNTIME handle: it is never serialized (the reflect descriptor marks it
	///       `bTransient`). `AlbedoAssetGuid` is the PERSISTENT identity behind it, so a `.mscene`
	///       round trip re-resolves the GPU texture from the asset hub instead of storing a device value.
	FRHITextureHandle AlbedoTexture{};

	/// @brief The static-mesh asset this instance draws, by STABLE identity (`{}` == a built-in mesh).
	///
	/// `MeshId` is a GPU-pool index and therefore meaningless after a reload; the guid is what a saved
	/// scene carries. A loader resolves the guid through `IAssetService` + `IRenderKitService` and writes
	/// the resulting `MeshId` back, which is exactly the same path `SpawnPrefab` takes.
	/// @note 16 plain bytes, so the component stays `trivially copyable` (and a legal chunk column).
	FAssetGuid MeshAssetGuid{};

	/// @brief The texture asset behind `AlbedoTexture`, by STABLE identity (`{}` == no albedo map).
	FAssetGuid AlbedoAssetGuid{};
};

/// @brief Camera parameters owned by the game side.
/// @note No `Aspect` field: aspect ratio is derived by the renderer from the target extent, so the same
///       camera works in a full window, a split viewport or an editor panel of any shape.
struct FCameraComponent
{
	FVec3 Target      = { 0.0f, 0.0f, 0.0f };
	FVec3 Up          = { 0.0f, 1.0f, 0.0f };
	float FovYRadians = 60.0f * KDegToRad;
	float NearZ       = 0.1f;
	float FarZ        = 500.0f;
	bool  bPrimary    = true;
};

static_assert(std::is_trivially_copyable_v<FTransformComponent>
		&& std::is_trivially_copyable_v<FVelocityComponent>
		&& std::is_trivially_copyable_v<FMeshRenderComponent>
		&& std::is_trivially_copyable_v<FCameraComponent>,
	"Standard ECS components must stay trivially copyable (chunk memcpy / SoA columns)");

} // namespace Maho