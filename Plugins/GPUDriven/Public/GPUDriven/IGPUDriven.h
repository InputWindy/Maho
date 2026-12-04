/// @file
/// @brief Pure interface for the GPU-DRIVEN geometry mechanism (`IGPUDrivenService`): one SoA
///        "mega" geometry pool, a per-frame GPU scene of instances, a compute cull pass and ONE
///        multi-draw-indirect call, instead of one CPU draw call per object.
///
/// Design red lines this header encodes (each one is a build-level guarantee, not a convention):
///   - **ZERO app assumption.** Nothing here names an entity, a level, a material, a camera component
///     or a game mode: it speaks about mesh ranges, instances, a view and a draw count. The game side
///     decides what those mean, so `GPUDriven.dll` installs in a CLI / headless process exactly like it
///     does inside the game.
///   - **ZERO GPU type in the ABI.** No `vulkan.h`, no `IRHI` handle, no `IRender` handle: every value
///     below is plain data (`FMat4`, `FVec4`, `uint32`, spans). The plugin owns its own GPU buffers and
///     exposes only counters, so a consumer links the header-only `GPUDriven.Interfaces` target and
///     resolves the service through `Maho::GetService<IGPUDrivenService>()` at run time.
///   - **One pool, N ranges.** All meshes share ONE position / normal / uv0 vertex stream and ONE 32-bit
///     index stream; a mesh is a `(FirstIndex, IndexCount, VertexBase)` window, which is exactly what
///     `VkDrawIndexedIndirectCommand::FirstIndex` / `VertexOffset` address.
///   - **The CPU submits ONE draw.** The cull compute pass decides what is visible and writes the
///     indirect command list + the draw count; the graphics pass issues one
///     `DrawIndexedIndirectCount`. `GetLastFrameStats()` reports what the GPU actually chose.
///   - **Every category enum / field is called `Type`**, never `Kind`.
///
/// @note Mobile (Vulkan 1.1) contract: the RHI's indirect entry points are SAFE no-ops there, so this
///       plugin initializes, accepts meshes and instances, and simply draws nothing. A caller detects it
///       through `IsIndirectSupported()` instead of probing the device itself.
#pragma once

#include <Core/Module/ServiceRegistry.h>
#include <Math/IMath.h>
// `FRHITextureHandle` for the OPTIONAL cascade shadow atlas a view may sample. `RHI.Interfaces` is
// HEADER-ONLY (every handle is a plain value struct), so naming it here adds no `.lib` and leaves the
// plugin's PE import table at `MahoCore.dll + CRT + KERNEL32.dll`. Every value below that is NOT a handle
// (matrices, splits, cascade count) stays plain data, so a consumer that never asks for shadows is
// unaffected by the include.
#include <RHI/IRHI.h>
// The Cluster-LOD DAG a caller hands `RegisterNanoMesh`. Pure values only (`FNanoMeshAsset` is a POD
// container of `FVec3` / `FNanoCluster`), so this stays a ZERO-GPU, ZERO-RHI include: it is exactly the
// header-only `NanoMesh.Interfaces` target, never `NanoMesh.lib` (see `Plugins/GPUDriven/CMakeLists.txt`).
#include <NanoMesh/INanoMesh.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string_view>
#include <type_traits>
#include <vector>

#include <cmath>

namespace Maho
{

/// @brief The `MeshId` sentinel `RegisterMesh` answers on failure (`0 .. N-1` are dense and valid).
inline constexpr std::uint32_t KGPUDrivenInvalidMeshId = 0xFFFFFFFFu;

/// @brief A cap on registered mesh ranges (one range per mesh; the pool grows, the range table doesn't).
inline constexpr std::size_t KGPUDrivenMaxMeshRanges = 4096;

/// @brief A cap on instances per frame (the cull pass dispatches one thread per instance).
/// @brief Hard ceiling on instances (262144). The 10^5 benchmark in `RHIDemo` is what sets this: the pipeline
///        has to be representable at that scale before "O(1) submission" means anything.
inline constexpr std::size_t KGPUDrivenMaxInstances = 1u << 18;

/// @brief How many frustum planes a view declares (left / right / bottom / top / near / far).
inline constexpr std::uint32_t KGPUDrivenFrustumPlaneCount = 6;

/// @brief One quantized object-space position: `UNORM16` xyz inside the mesh's own AABB (+ pad).
///
/// 8 bytes instead of a `Float3`'s 12, at SUB-MILLIMETRE precision for a 20 m mesh: 65535 steps over 20 m is
/// 0.3 mm, so the worst-case error is ~0.15 mm. FP16 was rejected on purpose — its 10-bit mantissa loses
/// centimetres at that scale, which opens visible seams on large geometry.
struct FGPUDrivenQuantizedPosition
{
	std::uint16_t X = 0;
	std::uint16_t Y = 0;
	std::uint16_t Z = 0;
	std::uint16_t Pad = 0;
};

/// @brief Octahedral unit-normal encoding (`SNORM16` x2, 4 bytes).
struct FGPUDrivenQuantizedNormal
{
	std::int16_t X = 0;
	std::int16_t Y = 0;
};

/// @brief The CANONICAL position codec — the vertex stage mirrors this arithmetic exactly.
[[nodiscard]] inline FGPUDrivenQuantizedPosition QuantizePosition(const FVec3& Local, const FVec3& Min,
	const FVec3& Extent) noexcept
{
	const auto Unit = [](float Value)
	{
		const float Clamped = (Value < 0.0f) ? 0.0f : ((Value > 1.0f) ? 1.0f : Value);
		return static_cast<std::uint16_t>(Clamped * 65535.0f + 0.5f);
	};
	FGPUDrivenQuantizedPosition Result;
	Result.X = Unit(Extent.X > 0.0f ? (Local.X - Min.X) / Extent.X : 0.0f);
	Result.Y = Unit(Extent.Y > 0.0f ? (Local.Y - Min.Y) / Extent.Y : 0.0f);
	Result.Z = Unit(Extent.Z > 0.0f ? (Local.Z - Min.Z) / Extent.Z : 0.0f);
	return Result;
}

/// @brief Inverse of `QuantizePosition` (the exact expression the vertex stage evaluates).
[[nodiscard]] inline FVec3 DequantizePosition(const FGPUDrivenQuantizedPosition& Quantized,
	const FVec3& Min, const FVec3& Extent) noexcept
{
	constexpr float KInv = 1.0f / 65535.0f;
	return FVec3{ Min.X + static_cast<float>(Quantized.X) * KInv * Extent.X,
		Min.Y + static_cast<float>(Quantized.Y) * KInv * Extent.Y,
		Min.Z + static_cast<float>(Quantized.Z) * KInv * Extent.Z };
}

/// @brief Octahedral encode of a unit normal (the canonical form both sides share).
[[nodiscard]] inline FGPUDrivenQuantizedNormal EncodeOctahedralNormal(const FVec3& Normal) noexcept
{
	FVec3 Unit = Normal.Normalized();
	float Length = std::fabs(Unit.X) + std::fabs(Unit.Y) + std::fabs(Unit.Z);
	if (!(Length > 1.0e-8f))
	{
		return FGPUDrivenQuantizedNormal{};
	}
	Unit = Unit / Length;
	if (Unit.Z < 0.0f)
	{
		const float SignX = (Unit.X >= 0.0f) ? 1.0f : -1.0f;
		const float SignY = (Unit.Y >= 0.0f) ? 1.0f : -1.0f;
		const float FoldX = (1.0f - std::fabs(Unit.Y)) * SignX;
		const float FoldY = (1.0f - std::fabs(Unit.X)) * SignY;
		Unit = FVec3{ FoldX, FoldY, Unit.Z };
	}
	const auto Snap = [](float Value)
	{
		const float Clamped = (Value < -1.0f) ? -1.0f : ((Value > 1.0f) ? 1.0f : Value);
		return static_cast<std::int16_t>(Clamped * 32767.0f + (Clamped >= 0.0f ? 0.5f : -0.5f));
	};
	return FGPUDrivenQuantizedNormal{ Snap(Unit.X), Snap(Unit.Y) };
}

/// @brief Inverse of `EncodeOctahedralNormal` (the vertex stage's exact expression).
[[nodiscard]] inline FVec3 DecodeOctahedralNormal(const FGPUDrivenQuantizedNormal& Quantized) noexcept
{
	constexpr float KInv = 1.0f / 32767.0f;
	float X = static_cast<float>(Quantized.X) * KInv;
	float Y = static_cast<float>(Quantized.Y) * KInv;
	const float Z = 1.0f - std::fabs(X) - std::fabs(Y);
	if (Z < 0.0f)
	{
		const float SignX = (X >= 0.0f) ? 1.0f : -1.0f;
		const float SignY = (Y >= 0.0f) ? 1.0f : -1.0f;
		const float FoldX = (1.0f - std::fabs(Y)) * SignX;
		const float FoldY = (1.0f - std::fabs(X)) * SignY;
		X = FoldX;
		Y = FoldY;
	}
	return FVec3{ X, Y, Z }.Normalized();
}

/// @brief Packs a UV pair into two `UNORM16` channels (4 bytes instead of a `Float2`'s 8).
[[nodiscard]] inline std::uint32_t PackUV(const FVec2& UV) noexcept
{
	const auto Unit = [](float Value)
	{
		const float Clamped = (Value < 0.0f) ? 0.0f : ((Value > 1.0f) ? 1.0f : Value);
		return static_cast<std::uint16_t>(Clamped * 65535.0f + 0.5f);
	};
	return (static_cast<std::uint32_t>(Unit(UV.X)) | (static_cast<std::uint32_t>(Unit(UV.Y)) << 16u));
}

/// @brief The largest of the three basis-vector lengths of `Matrix` (its maximum scale).
///
/// This is the conservative world-space radius factor: a unit local sphere becomes a sphere of at most
/// `ComputeMaxBasisLength * Radius`, whatever the rotation or the relative scale of the axes.
/// `AppendNanoMeshInstances` uses it for the cull bound, and the LOD kernels use the equivalent expression
/// (`max(length(M[0].xyz), length(M[1].xyz), length(M[2].xyz))`) so the CPU cut and the GPU cut agree.
///
/// The name is deliberately explicit: `MaxBasisLength` already exists as a file-local helper in
/// `MeshFeatureModule.cpp`, and an unqualified call there would become ambiguous through ADL on `FMat4`.
[[nodiscard]] inline float ComputeMaxBasisLength(const FMat4& Matrix) noexcept
{
	const FVec3 BasisX{ Matrix.At(0, 0), Matrix.At(0, 1), Matrix.At(0, 2) };
	const FVec3 BasisY{ Matrix.At(1, 0), Matrix.At(1, 1), Matrix.At(1, 2) };
	const FVec3 BasisZ{ Matrix.At(2, 0), Matrix.At(2, 1), Matrix.At(2, 2) };
	return (std::max)(BasisX.Length(), (std::max)(BasisY.Length(), BasisZ.Length()));
}

/// @brief The handle `RegisterNanoMesh` answers: a CONTIGUOUS run of mesh ranges, one per cluster.
///
/// A NanoMesh asset is not one mesh range but `ClusterCount` of them (`Flags` bit 0 == 1), all sharing ONE
/// pool window for the vertex / index streams. The run is contiguous by construction (a released run is
/// reused, otherwise the table's end is appended to) so `MeshId == FirstRangeId + ClusterIndex` is the
/// cluster's range, which is what `AppendNanoMeshInstances` expands into one instance per cluster.
struct FGPUDrivenNanoMeshHandle
{
	/// @brief The range id of cluster 0 (`KGPUDrivenInvalidMeshId` when invalid).
	std::uint32_t FirstRangeId = KGPUDrivenInvalidMeshId;

	/// @brief How many clusters (== how many contiguous mesh ranges) this asset owns.
	std::uint32_t ClusterCount = 0;

	[[nodiscard]] constexpr bool IsValid() const noexcept
	{
		return FirstRangeId != KGPUDrivenInvalidMeshId && ClusterCount > 0u;
	}

	[[nodiscard]] constexpr std::uint32_t GetLastRangeId() const noexcept
	{
		return FirstRangeId + ((ClusterCount > 0u) ? (ClusterCount - 1u) : 0u);
	}
};

static_assert(std::is_trivially_copyable_v<FGPUDrivenNanoMeshHandle>,
	"The NanoMesh handle crosses the DLL boundary by value: it must stay a POD");

/// @brief One mesh to append to the shared pool: SoA vertex streams plus 32-bit indices.
///
/// Every span must agree with `Positions.size()` (except `Indices`, which is 3 per triangle). A mesh
/// whose streams disagree is rejected with `KGPUDrivenInvalidMeshId` instead of being uploaded.
/// @note Register meshes at a frame boundary (level load): it appends to the pool and may re-upload it.
struct FGPUDrivenMeshDesc
{
	/// @brief Object-space positions (one per vertex).
	std::span<const FVec3> Positions;

	/// @brief Unit normals, parallel to `Positions`.
	std::span<const FVec3> Normals;

	/// @brief Texture coordinates, parallel to `Positions`.
	std::span<const FVec2> UV0;

	/// @brief Optional tangents (`xyz` = unit tangent, `w` = handedness +/-1), parallel to `Positions`.
	///
	/// An EMPTY span means "this mesh has no tangent stream": the pool fills the stream's default
	/// `{1, 0, 0, 1}` for its window, so a `Tangent` attribute location still decodes to a usable basis.
	/// The FIRST registration that carries one lazily creates the tangent pool buffer and back-fills the
	/// vertices already resident, which is what keeps a pool that never sees a tangent at zero extra bytes.
	std::span<const FVec4> Tangents;

	/// @brief Optional vertex colours (linear RGBA), parallel to `Positions`.
	///
	/// An EMPTY span means "no vertex colour": the pool fills the default opaque white `{1, 1, 1, 1}`,
	/// which is the neutral value a fragment stage multiplies in (so a mesh registered before the colour
	/// stream existed renders exactly as it did). Lazily allocated for the same reason as `Tangents`.
	std::span<const FVec4> Colors;

	/// @brief 32-bit index list (three per triangle), indexing this mesh's OWN vertices (0-based).
	std::span<const std::uint32_t> Indices;

	/// @brief Diagnostic name (`"Crate"`); never a lookup key.
	std::string_view DebugName;
};

/// @brief How many render-state buckets the visible set is partitioned into.
///
/// A bucket is a RENDER STATE, not a material: `Opaque`, `AlphaTest`, `TwoSided`, `Custom`. The cull pass
/// compacts each one into its own run of draw commands and its own counter, so the draw stage issues ONE
/// `DrawIndexedIndirectCount` per bucket instead of sorting the whole list on the GPU (an O(N log N) sort
/// for something a 4-way bucket partition does in O(N)).
inline constexpr std::uint32_t KGPUDrivenBucketCount = 4;

/// @brief One instance the GPU scene renders this frame.
///
/// `BoundsCenter` / `BoundsRadius` are in WORLD space and are what the cull pass tests, so a caller must
/// publish a bound that really encloses the transformed mesh — a bound of radius 0 disables culling for
/// that instance (it is always drawn, which is the safe default).
struct FGPUDrivenInstanceDesc
{
	/// @brief Object-to-world transform (the shader multiplies positions by it).
	FMat4 Model = FMat4::Identity();

	/// @brief Linear RGBA multiplied into the fragment colour (alpha < 1 is returned as-is).
	FVec4 Tint{ 1.0f, 1.0f, 1.0f, 1.0f };

	/// @brief World-space centre of the culling bound.
	FVec3 BoundsCenter{};

	/// @brief World-space radius of the culling bound (`<= 0` means "always visible").
	float BoundsRadius = 0.0f;

	/// @brief Which registered mesh range this instance draws.
	std::uint32_t MeshId = KGPUDrivenInvalidMeshId;

	/// @brief Opaque per-instance payload the game may use to map a GPU draw back to its own object.
	std::uint32_t UserData = 0;

	/// @brief Which render-state bucket this instance belongs to (`0 .. KGPUDrivenBucketCount-1`).
	///
	/// Clamped by the plugin (an out-of-range value falls into the last bucket rather than being dropped),
	/// so a caller that never sets it lands in bucket 0 — one bucket, one draw, exactly the old behaviour.
	std::uint32_t Bucket = 0;

	/// @brief Which registered material shades this instance (`GetGPUDrivenMaterialRegistry()`).
	///
	/// `0` is the built-in default, so a caller that never sets it renders unchanged; an out-of-range id
	/// falls back to it instead of reading another material's record.
	std::uint32_t MaterialId = 0;
};

/// @brief How many views one frame may declare (main / shadow cascades / reflection probes).
///
/// EIGHT, not four: a frame that renders a real 4-cascade sun CSM publishes ONE depth-only caster view per
/// cascade AND the main colour view (5), plus room for a planar reflection / probe. Four was exactly enough
/// for "the main view + three cascade tiles", which is a shadow setup that silently loses its last cascade
/// because `SetViews` truncates at the cap instead of failing. Every array below is sized by this constant,
/// and a caller that publishes one view pays nothing for the extra capacity (the per-view buffers are
/// created lazily, per live view).
inline constexpr std::uint32_t KGPUDrivenMaxViews = 8;

/// @brief One view: the camera matrix, the frustum, the lighting and the targets it draws into.
///
/// A view is a (camera, target pair) tuple, so the SAME resident GPU scene can be culled and drawn for the
/// main camera, a shadow cascade and a planar reflection in one frame — each with its own visible list and
/// its own draw arguments, never sharing a count.
///
/// Plane convention (the same one `Frustum` tests use everywhere): `dot(Point, xyz) + w >= 0` is inside.
/// A plane array of all zeros culls nothing (every instance passes), which keeps a caller that only
/// wants the MDI path from having to author planes.
struct FGPUDrivenViewDesc
{
	/// @brief View * Projection of the camera this frame draws from.
	FMat4 ViewProj = FMat4::Identity();

	/// @brief Six inward planes: `{xyz = unit normal, w = d}`.
	FVec4 FrustumPlanes[KGPUDrivenFrustumPlaneCount]{};

	/// @brief Unit vector TOWARDS the light (the fragment shading term).
	FVec3 LightDir{ 0.35f, 0.86f, 0.36f };

	/// @brief Camera world position (used for the specular / fog term).
	FVec3 CameraPos{};

	/// @brief Persistent colour target this view draws into (must exist via `CreateOrResizeRenderTarget`).
	///
	/// IGNORED when `bDepthOnly` is true: a depth-only view owns no colour attachment at all.
	std::string_view ColorTargetName;

	/// @brief Persistent depth target this view draws into.
	std::string_view DepthTargetName;

	/// @brief `true` renders this view as a PURE POSITION depth pass (depth prepass / shadow map).
	///
	/// The view then binds exactly ONE vertex stream (`Position`, 8 B/vertex) through
	/// `EVertexFactoryPassType::PositionOnly`, uses a depth-only pipeline with no colour attachment and
	/// no fragment stage, and never touches `ColorTargetName`. It is the machine-checkable form of "the
	/// same `FMeshGeometry` can be drawn as `Default` by the opaque pass and as `PositionOnly` by a depth
	/// prepass without paying for the three streams it never reads".
	bool bDepthOnly = false;

	/// @brief Whether Phase 1 clears Color/Depth before drawing (`true` by default for standalone tests;
	///        set `false` when an upstream Setup pass such as `RenderKit.SceneClearPass` already cleared
	///        the targets with the project's backdrop colour).
	///
	/// `true` is the safe standalone default: a process that installs only `GPUDriven` gets a defined
	/// image instead of whatever the swapchain happened to contain. A game pipeline clears ONCE in its
	/// own `Setup` stage (the window backplate) and then asks every 3D view to `Load`, so the deep
	/// blue-grey backdrop survives the geometry pass -- which is what makes "the frame is the backdrop
	/// plus the scene" observable from a captured image.
	bool bClearTargets = true;

	/// @brief `true` enables the Nanite-style Visibility Buffer pipeline for this view.
	///
	///   Pass 1 (`GPUDriven.VisBuffer`): rasterizes visible clusters into an `R32G32_UInt` Visibility Buffer
	///     (`r = InstanceId + 1`, where `0` = sky/empty; `g = (MeshRangeId << 16) | (TriangleId & 0xFFFF)`)
	///     with hardware depth testing — ZERO material / texture / lighting work during rasterization. The
	///     pass does its own software vertex pull (four Set 0 storage buffers) and draws an IDENTITY index
	///     buffer, which is how it derives the triangle index without `gl_PrimitiveID` (that builtin declares
	///     the SPIR-V `Geometry` capability, which a Vulkan device without the `geometryShader` feature must
	///     reject — the engine's RHI does not enable it, and this plugin may not change the RHI).
	///   Pass 2 (`GPUDriven.VisResolve`): a full-screen GRAPHICS pass (`Draw(3, 1, 0, 0)`) that reads the
	///     visibility buffer with `texelFetch`, fetches the three indices and the three quantized vertices
	///     from the pool buffers, computes exact perspective-correct barycentrics plus the ANALYTICAL
	///     screen-space `dUV/dx, dUV/dy`, and shades each visible pixel ONCE (zero 2x2 quad overdraw!). It is
	///     a graphics pass — not a compute pass — because the colour target is not guaranteed to carry the
	///     `Storage` usage bit.
	///
	/// The mode is only honoured on a device that really executes indirect draws and exposes the bindless
	/// albedo table (HighEnd / Desktop), and only while the live material count fits the resolve's inline
	/// block (32); anywhere else the view falls back to the existing Forward path silently, so the same scene
	/// description renders on both tracks.
	///
	/// Note: `GPUDriven` still knows ZERO about `VirtualTexture` — the Visibility Buffer texture and the pool
	/// buffers are also exposed through `IGPUDrivenVisibilityAccess`, so ANY external shading pass can consume
	/// them directly without linking a single `GPUDriven` type.
	bool bUseVisibilityBuffer = false;

	// ── APPENDED ABI (every field defaults to the pre-existing behaviour) ───────────────────────────
	//
	// Everything below was added AFTER `bUseVisibilityBuffer`, so a consumer that aggregate-initialises this
	// struct keeps byte-identical behaviour: `false` / `0` / an invalid handle reproduce exactly what the
	// plugin did before these fields existed.

	/// @brief `true` emits PHYSICAL LINEAR HDR instead of the legacy `pow(1/2.2)`-encoded LDR colour.
	///
	/// The legacy path writes `pow(clamp(Linear, 0, 1), 1/2.2)` into the caller's target. That is correct
	/// for a demo that displays the target directly, and WRONG for a caller that composites the geometry
	/// into an HDR scene a tone mapper later gamma-encodes (the double gamma lifts a 0.05 shadow to 0.26,
	/// which is the "the whole image looks like it is behind a sheet of milk" symptom).
	///
	/// When this is `true` the fragment stage:
	///   - sRGB-DECODES a bindless albedo texture (`pow(Albedo, 2.2)`), because `IPCGMaterial`'s albedo is
	///     authored gamma-encoded;
	///   - lights with a PHYSICAL HEMISPHERE sky model (a 0.10 ground / 0.14 sky ambient, i.e. 8-10x darker
	///     than the direct sun) instead of the flat `0.22 + 0.78 * NdotL` grey wash;
	///   - writes `max(Color, 0)` with NO `pow` and NO upper clamp, so a real HDR value survives.
	/// Default `false` keeps `RHIDemo` / `Scene3DDemo` / `AgentHost` pixel-for-pixel unchanged.
	bool bLinearOutput = false;

	/// @brief `true` makes a depth-only view use a STANDARD `[0, 1]` depth range (`LessOrEqual`).
	///
	/// The engine is Reverse-Z (`Greater`, clear `0.0`). A classic orthographic CSM light matrix is NOT:
	/// it is `[0, 1]` with the NEAR plane at `0`, so it must compare with `LessOrEqual` and clear to
	/// `1.0`. Default `false` keeps the Reverse-Z contract of every existing depth pass.
	bool bStandardDepthCompare = false;

	/// @brief `true` bakes the CSM constant + slope depth bias into the depth-only pipeline.
	///
	/// A shadow caster is rasterised from the LIGHT, so its depth is compared against a receiver a texel
	/// away: without a bias the terrain shadows itself with acne. Default `false` (no bias) keeps the
	/// existing depth prepass bit-exact.
	bool bDepthBias = false;

	/// @brief OPTIONAL cascade shadow atlas (a `2 x 2` tile grid: 4 cascades in ONE texture).
	///
	/// Ignored unless `ShadowCascadeCount > 0`. The tiles are addressed as
	/// `uv = (tileXY + localUv) * 0.5`, matching `Atmosphere`'s `AtmosphereShadowAtlasUv`, so the same
	/// atlas can be sampled by the terrain, the water and the volumetric fog. The atlas is a STANDARD
	/// `[0, 1]` depth map (near `0`, far `1`) rendered with `bStandardDepthCompare` + `bDepthBias`.
	FRHITextureHandle ShadowAtlas{};

	/// @brief World -> light-clip matrix per cascade (`ShadowCascadeCount` entries are read).
	FMat4 ShadowViewProj[4]{};

	/// @brief `x` = the cascade's far view distance (metres); `yzw` reserved.
	///
	/// A receiver at view distance `d` picks the FIRST cascade with `d <= Splits[c].X`, exactly like
	/// `AtmosphereSelectCascade`, so the geometry pass and the fog agree about which cascade owns a pixel.
	FVec4 ShadowSplits[4]{};

	/// @brief How many cascades of `ShadowAtlas` / `ShadowViewProj` are live (`0` = no shadow sampling).
	std::uint32_t ShadowCascadeCount = 0u;

	/// @brief `0..1` multiplier on the shadow term (`1` = the atlas is fully trusted).
	float ShadowStrength = 1.0f;

	/// @brief How much the shadowed direct term is lifted so a shadow reads as "in shadow", not "black".
	float ShadowAmbient = 0.0f;

	/// @brief OPTIONAL sub-viewport of the target this view rasterises into.
	///
	/// All four are INCLUSIVE pixel edges INCLUSIVE-origin: `(ViewportX, ViewportY)` is the top-left. A
	/// `ViewportWidth == 0` or `ViewportHeight == 0` means "the whole target", which is what every
	/// pre-existing caller gets. This is what lets FOUR cascades render into the four `1024 x 1024`
	/// quadrants of one `2048 x 2048` 2x2 atlas WITHOUT clearing each other: the render area is still the
	/// whole texture (so `bClearTargets == false` preserves the other three tiles) while the rasteriser is
	/// scissored to this quadrant.
	std::uint32_t ViewportX = 0u;
	std::uint32_t ViewportY = 0u;
	std::uint32_t ViewportWidth = 0u;
	std::uint32_t ViewportHeight = 0u;
};

/// @brief One in-place instance update: the slot to overwrite plus the new value.
///
/// The delta form of `SetInstances`. A world that moves a handful of objects per frame must not re-upload a
/// 100k-entry table: it publishes only the entries that actually changed, and the plugin scatters them into
/// the resident GPU scene. `Index` is the position in the table published by `SetInstances` (or by an
/// earlier update), so the caller owns that mapping.
struct FGPUDrivenInstanceUpdate
{
	/// @brief Target row in the GPU scene (`>= InstanceCount` is ignored, never clamped onto another row).
	std::uint32_t Index = 0;

	/// @brief The new value for that row.
	FGPUDrivenInstanceDesc Instance{};
};

/// @brief What the GPU actually did last frame (the observable that proves culling ran).
struct FGPUDrivenFrameStats
{	/// @brief Instances published by `SetInstances`.
	std::uint32_t Instances = 0;

	/// @brief Mesh ranges registered in the pool.
	std::uint32_t MeshRanges = 0;

	/// @brief Draw commands the cull pass wrote (== `Visible` when the count buffer was read back).
	std::uint32_t DrawCalls = 0;

	/// @brief Instances the cull pass kept (`0` until `GetGpuVisibleCount` read the counter back).
	std::uint32_t Visible = 0;

	/// @brief How many rows the GPU scene had scattered into it last frame (`0` when nothing changed).
	///
	/// The observable behind the "delta, not full re-upload" claim: a steady-state frame that only moves ten
	/// objects must report `10`, and a frame with no change must report `0` (and record no scatter pass).
	std::uint32_t Scattered = 0;
};

/// @brief The TLAS hierarchy's counters: the observable that proves the acceleration structure is LIVE.
///
/// `bActive` is the single answer to "is the hierarchical path really running this frame?": it is true
/// only when the `SpatialAccel` plugin is installed, the caller left `SetHierarchicalCullingEnabled(true)`
/// and a TLAS was built AND uploaded to the device. Everything else in this struct is then a real counter
/// of the resident tree -- never a re-derivation.
///
/// `RefitCount` vs `RebuildCount` is the "delta, not a rebuild" contract in observable form: a frame that
/// only MOVES objects (`UpdateInstances`) bumps `RefitCount` and leaves the node array's topology (and
/// `NodeCount`) untouched, while a wholesale `SetInstances` bumps `RebuildCount`.
struct FGPUDrivenBvhStats
{
	/// @brief Internal nodes in the resident TLAS (`0` when the hierarchy is inactive).
	std::uint32_t NodeCount = 0;

	/// @brief Instances (primitives) the TLAS addresses.
	std::uint32_t PrimCount = 0;

	/// @brief How many in-place `RefitBvh` calls have run (monotone).
	std::uint32_t RefitCount = 0;

	/// @brief How many full `BuildDynamicLBVH` calls have run (monotone).
	std::uint32_t RebuildCount = 0;

	/// @brief `true` when this frame's cull is really gated by the hierarchy (see above).
	bool bActive = false;
};

/// @brief The virtual-geometry page pool's counters (the observable that proves streaming ran).
///
/// Every number is a direct counter of the resident pool, never a re-derivation: `ResidentPages` counts
/// the pages whose windows are live RIGHT NOW (the Root Page of every asset included, because it is never
/// evicted), and `StreamedInPages` / `EvictedPages` are monotone totals, so a test can assert that a page
/// really went in and later really went out.
struct FGPUDrivenStreamingStats
{
	/// @brief Pages whose geometry is in the physical pool right now (never more than `TotalPages`).
	std::uint32_t ResidentPages = 0;

	/// @brief Pages registered by every live `RegisterStreamingNanoMesh` asset.
	std::uint32_t TotalPages = 0;

	/// @brief Monotone total of pages that were streamed IN from their `VFS` byte range.
	std::uint64_t StreamedInPages = 0;

	/// @brief Monotone total of pages LRU-evicted out of the physical pool.
	std::uint64_t EvictedPages = 0;

	/// @brief Monotone total of GPU feedback requests the CPU consumed.
	std::uint64_t FeedbackRequestsTotal = 0;

	/// @brief Bytes the resident pages occupy in the physical pool.
	std::uint64_t PoolUsedBytes = 0;

	/// @brief The budget `SetGeometryPoolBudgetBytes` was set to.
	std::uint64_t PoolBudgetBytes = 0;
};

/// @brief The GPU-driven geometry mechanism (implemented by the anonymous `GPUDriven.dll` plugin).
///
/// Threading contract: `Initialize` / `Shutdown` / `RegisterMesh` / `ClearMeshes` / `SetInstances` /
/// `SetView` / `SetRenderTargets` are FRAME-THREAD calls (they create GPU objects or publish state);
/// the pure queries are safe from any thread. `GetGpuVisibleCount` BLOCKS on a device readback, so it
/// belongs at a frame boundary (a test, a stats overlay), never inside a pass.
class IGPUDrivenService
{
public:
	virtual ~IGPUDrivenService() = default;

	/// @brief Creates the per-slot instance buffers and the range table, and registers the draw feature.
	///
	/// @param MaxInstances  Upper bound on instances per frame (clamped into `[1, KGPUDrivenMaxInstances]`).
	/// @param MaxMeshRanges Upper bound on registered meshes (clamped into `[1, KGPUDrivenMaxMeshRanges]`).
	/// @return `false` when `IRHI` / `IRenderService` are absent or not initialized. Nothing is left
	///         half-initialized: a failure releases everything this call created.
	/// @note The renderer must be up FIRST: the pipeline cache and the RDG belong to it, and the feature
	///       this registers is walked by the renderer's own per-stage loop.
	virtual bool Initialize(std::uint32_t MaxInstances = 65536,
		std::uint32_t MaxMeshRanges = 4096) = 0;

	/// @brief Releases every GPU object this plugin owns. Idempotent, safe after a failed `Initialize`.
	virtual void Shutdown() = 0;

	[[nodiscard]] virtual bool IsInitialized() const noexcept = 0;

	/// @brief `true` when the device really executes indirect draws (Desktop / HighEnd).
	///
	/// `false` on Mobile (Vulkan 1.1), where the RHI's indirect entry points are safe no-ops: this plugin
	/// then uploads and culls normally but issues no visible geometry.
	[[nodiscard]] virtual bool IsIndirectSupported() const noexcept = 0;

	// ── The mega geometry pool ─────────────────────────────────────────────────────────────

	/// @brief Appends one mesh to the shared pool and returns its dense `MeshId`.
	///
	/// The vertex streams are concatenated and the index list is stored pool-relative, so the mesh draws
	/// with `FirstIndex = Range.FirstIndex`, `VertexOffset = Range.VertexBase` and `IndexCount` exactly
	/// as the descriptor declared. A degenerate descriptor (empty / mismatched streams) is rejected.
	/// @return `MeshId`, or `KGPUDrivenInvalidMeshId` when the range table is full or a stream is invalid.
	virtual std::uint32_t RegisterMesh(const FGPUDrivenMeshDesc& Desc) = 0;

	/// @brief Drops every registered range and rewinds the pool (the GPU buffers are kept for reuse).
	virtual void ClearMeshes() = 0;

	/// @brief Releases one mesh's pool window so a later `RegisterMesh` can reuse it.
	///
	/// The window goes back to the sub-allocator and is MERGED with its neighbours, so a load/unload cycle
	/// returns the pool to its initial fragmentation instead of growing. Instances still naming this
	/// `MeshId` become invisible (the range is dead), never drawn against a recycled window.
	/// @return `false` when `MeshId` is not a live range.
	virtual bool UnregisterMesh(std::uint32_t MeshId) = 0;

	/// @brief How many mesh ranges are registered right now.
	[[nodiscard]] virtual std::size_t GetMeshRangeCount() const noexcept = 0;

	/// @brief Total vertices currently resident in the pool (diagnostics / capacity assertions).
	[[nodiscard]] virtual std::size_t GetPoolVertexCount() const noexcept = 0;

	/// @brief Total bytes this pool has ever pushed to the GPU (the "append is a delta" observable).
	///
	/// Appending N meshes must add only their own bytes: a whole-pool re-upload would make this counter jump
	/// by hundreds of times that. It is the machine-checkable form of "the pool never re-uploads itself".
	[[nodiscard]] virtual std::uint64_t GetUploadedBytesTotal() const noexcept = 0;

	// ── Cluster-LOD geometry (`INanoMeshService` assets) ──────────────────────────────────

	/// @brief Registers a whole Cluster-LOD DAG: ONE shared pool window + one range PER cluster.
	///
	/// The vertex / index streams are quantized into a single contiguous pool window (one vertex buffer
	/// region + one index buffer region, never one per cluster), and every cluster becomes one
	/// `80 B FGPUDrivenMeshRangeGpu` with `Flags` bit 0 set, `Min.w = SelfError`,
	/// `Extent.w = ParentError` and the two local bounding spheres the LOD cut projects.
	///
	/// The returned ranges are CONTIGUOUS (`MeshId == FirstRangeId + ClusterIndex`), which is what lets
	/// `AppendNanoMeshInstances` expand the asset and a later `UnregisterNanoMesh` return the whole run.
	///
	/// @return A handle, or an invalid one (with the pool untouched) for an invalid asset, an out-of-range
	///         index or a range table that cannot hold `Clusters.size()` more entries.
	virtual FGPUDrivenNanoMeshHandle RegisterNanoMesh(const FNanoMeshAsset& Asset) = 0;

	/// @brief Returns the whole shared window and every cluster range of a `RegisterNanoMesh` handle.
	///
	/// The vertex / index windows go back to the sub-allocators (so a register/unregister cycle leaves the
	/// pool footprint flat) and every cluster range is marked dead, so an instance that still names one is
	/// skipped by the cull instead of being drawn against a recycled window. Idempotent: a stale handle
	/// answers `false` and changes nothing.
	virtual bool UnregisterNanoMesh(FGPUDrivenNanoMeshHandle Handle) = 0;

	/// @brief Expands one object's transform into ONE instance per cluster of `Handle`.
	///
	/// This is the convenience the Cluster-LOD path exists for: the caller publishes an object (a model
	/// matrix, a material, a bucket) and gets `ClusterCount` instance descriptors, each naming its own
	/// cluster range and carrying a WORLD-space cull bound derived from the cluster's local sphere
	/// (`center = Model * LocalBounds.xyz`, `radius = LocalBounds.w * ComputeMaxBasisLength(Model)`). The GPU
	/// then keeps only the clusters that form the current LOD cut, so one object costs one resident GPU scene
	/// and the visible triangle count follows the camera instead of the asset.
	///
	/// @param Template         The object: `Model` / `Tint` / `Bucket` / `MaterialId` / `UserData` are inherited.
	/// @param OutInstances     Appended to (never cleared), so several objects batch into one `SetInstances`.
	virtual void AppendNanoMeshInstances(FGPUDrivenNanoMeshHandle Handle,
		const FGPUDrivenInstanceDesc& Template,
		std::vector<FGPUDrivenInstanceDesc>& OutInstances) const = 0;

	/// @brief Publishes the normalized screen-space error budget of the Cluster-LOD cut.
	///
	/// A cluster is drawn when its OWN error projects at or below this value AND its PARENT's error projects
	/// above it, i.e. this is the screen-space error the coarser representation would introduce. Lower is
	/// denser geometry. Clamped into `[1e-5, 1.0]`; the default is `0.005`.
	virtual void SetLodErrorThreshold(float NormalizedScreenError) = 0;

	/// @brief The current Cluster-LOD screen-space error budget (see `SetLodErrorThreshold`).
	[[nodiscard]] virtual float GetLodErrorThreshold() const noexcept = 0;

	// ── Virtual-geometry streaming (fixed physical page pool + GPU feedback + LRU) ─────────

	/// @brief Sets the byte budget of the fixed physical page pool (default 64 MiB).
	///
	/// The pool is bounded on purpose: a scene with gigabytes of cooked geometry must render from a
	/// working set that fits, so a page that does not fit is either never streamed or evicted. A budget
	/// BELOW the resident Root Pages is allowed (the Root Page is never evicted): the pool then simply
	/// never grows a streaming page.
	virtual void SetGeometryPoolBudgetBytes(std::uint64_t MaxBytes) = 0;

	/// @brief Registers a PAGED NanoMesh: only Page 0 (the Root Page) is uploaded immediately.
	///
	/// Every other page starts `NotResident`: its clusters carry `KMeshRangeFlagNotResident`, are skipped by
	/// the GPU cull, and are requested through the GPU feedback buffer once an instance of the asset is on
	/// screen. Until a streaming page arrives, its PARENT cluster keeps being drawn (`SelfProj` is ignored
	/// for a cluster with unresident children), which is what makes the coarse level a hole-free fallback.
	///
	/// @param RootAndMeta The cooked asset (its `Pages` table is the streaming plan; the vertex / normal /
	///                    UV0 streams are kept as the CPU mirror a page upload quantizes from).
	/// @param VirtualPath The `VFS` path the page index bytes are read back from with
	///                    `ReadFileRange(Path, Page.FileOffset, Page.ByteSize, ...)`. An EMPTY path means
	///                    "in-memory only": pages still stream (from the CPU mirror) but do not touch VFS.
	/// @return A handle whose `ClusterCount` is `asset.Clusters.size()`, or an invalid one when the asset is
	///         not paged / not valid / the range table cannot hold its clusters.
	virtual FGPUDrivenNanoMeshHandle RegisterStreamingNanoMesh(const FNanoMeshAsset& RootAndMeta,
		std::string_view VirtualPath) = 0;

	/// @brief The page pool's counters (never blocks, never touches the GPU).
	[[nodiscard]] virtual FGPUDrivenStreamingStats GetStreamingStats() const noexcept = 0;

	// ── The GPU scene ──────────────────────────────────────────────────────────────────────

	/// @brief Publishes this frame's instances (copied, so the caller keeps ownership of its array).
	///
	/// Instances whose `MeshId` is not a live range are skipped by the cull pass, never drawn with a stale
	/// range. A count above `MaxInstances` is truncated at the cap rather than rejected.
	virtual void SetInstances(std::span<const FGPUDrivenInstanceDesc> Instances) = 0;

	/// @brief How many instances are published (the count `SetInstances` truncated to the cap).
	[[nodiscard]] virtual std::size_t GetInstanceCount() const noexcept = 0;

	/// @brief Overwrites specific rows of the GPU scene, re-uploading ONLY those rows.
	///
	/// This is the steady-state path: a moving object publishes one update, the plugin writes one 128 B
	/// scatter record and lets a compute pass fold it into the resident scene. Batching many updates in one
	/// call is the intended usage (one dispatch for the whole batch), and an empty span is a no-op that
	/// records nothing at all.
	///
	/// @note The CPU mirror is updated too, so a later `GetLastFrameStats()` / re-publish sees the same data.
	///       An `Index` beyond the published count is SKIPPED (never folded onto row 0), which keeps a stale
	///       index from silently teleporting an unrelated object.
	virtual void UpdateInstances(std::span<const FGPUDrivenInstanceUpdate> Updates) = 0;

	// ── Hierarchical (TLAS) instance culling ───────────────────────────────────────────────

	/// @brief Enables / disables the TLAS hierarchy gate of the cull pass (default `true`).
	///
	/// When enabled AND the `SpatialAccel` plugin is installed, `SetInstances` builds a 64 B Morton LBVH
	/// over the instance bounds, `UpdateInstances` refits it IN PLACE, and a `GPUDriven.BvhCull` compute
	/// pass walks that tree on the device to produce a per-instance candidate mask. The existing cull then
	/// skips an instance whose mask bit is 0 before it pays for the range fetch, the Cluster-LOD
	/// projection or the HZB taps.
	///
	/// The mask is CONSERVATIVE by construction (a subtree is only rejected when its bounding box is
	/// outside a frustum plane, and an instance's sphere is inside that box), so the visible set -- and
	/// therefore every pixel of every frame -- is bit-for-bit what the flat cull produced. With the plugin
	/// ABSENT the whole path is skipped and the cull runs exactly as it always did: no error, no warning,
	/// no regression.
	virtual void SetHierarchicalCullingEnabled(bool bEnabled) = 0;

	/// @brief Whether the hierarchy gate is enabled (the switch's own value, never "is it active").
	[[nodiscard]] virtual bool IsHierarchicalCullingEnabled() const noexcept = 0;

	/// @brief The resident TLAS counters (`bActive` says whether the hierarchy really gated this frame).
	[[nodiscard]] virtual FGPUDrivenBvhStats GetLastFrameBvhStats() const noexcept = 0;

	/// @brief Publishes this frame's view (camera matrix + frustum planes + light).	///
	/// Single-view convenience: it overwrites view 0 and keeps any target names already set. A frame that
	/// needs several views (shadow cascades, reflections) calls `SetViews` instead.
	virtual void SetView(const FGPUDrivenViewDesc& View) = 0;

	/// @brief Publishes EVERY view this frame renders, replacing the previous set.
	///
	/// Each view owns its frustum, its camera and (optionally) its own target pair; the plugin culls the
	/// shared GPU scene once per view and issues one `DrawIndexedIndirectCount` per view. Views beyond
	/// `KGPUDrivenMaxViews` are ignored.
	/// @return How many views were accepted (the count `GetViewCount()` will report).
	virtual std::uint32_t SetViews(std::span<const FGPUDrivenViewDesc> Views) = 0;

	/// @brief How many views are published right now.
	[[nodiscard]] virtual std::uint32_t GetViewCount() const noexcept = 0;

	/// @brief Names the persistent render targets view 0 draws into.
	///
	/// Both must already exist through `IRenderService::CreateOrResizeRenderTarget`; the feature imports
	/// them per frame and resizes with them. Until both are named, no pass is recorded for that view.
	virtual void SetRenderTargets(std::string_view ColorTargetName,
		std::string_view DepthTargetName) = 0;

	// ── Observability ──────────────────────────────────────────────────────────────────────

	/// @brief Counters from the last built frame (never blocks).
	[[nodiscard]] virtual FGPUDrivenFrameStats GetLastFrameStats() const noexcept = 0;

	/// @brief Reads one view's GPU draw counter back and reports how many instances survived culling.
	///
	/// This is the verification hook: it proves the cull pass ran on the device (per view) and did not keep
	/// everything unconditionally. BLOCKING (one device readback), so call it at a frame boundary.
	/// @param ViewIndex Which published view to read (`>= GetViewCount()` answers `false`).
	/// @return `false` when the plugin is not initialized / indirect draws are unsupported.
	virtual bool GetGpuVisibleCount(std::uint32_t ViewIndex, std::uint32_t& OutVisible) = 0;

	/// @brief How many instances the previous-frame pyramid DEFERRED for this view (Phase-2 candidates).
	///
	/// A deferred instance is not culled yet: it is queued for a re-test against the pyramid built from the
	/// CURRENT frame. This accessor exists so a regression can prove the queue is populated -- without a
	/// populated queue the two-phase loop is untested.
	virtual bool GetGpuDeferredCount(std::uint32_t ViewIndex, std::uint32_t& OutDeferred) = 0;

	/// @brief Reads one view's PER-BUCKET counters back (the proof that bucketing really partitioned).
	///
	/// Same blocking contract as `GetGpuVisibleCount`. A caller that never sets `Bucket` sees every visible
	/// instance in `OutCounts[0]` and zeros elsewhere, which is exactly the single-bucket behaviour.
	virtual bool GetGpuBucketCounts(std::uint32_t ViewIndex,
		std::uint32_t (&OutCounts)[KGPUDrivenBucketCount]) = 0;
};

/// @brief Anonymous cross-DLL lookup of the GPU-driven service (`nullptr` when not installed).
[[nodiscard]] inline IGPUDrivenService* GetGPUDriven() noexcept
{
	return GetService<IGPUDrivenService>();
}

static_assert(std::is_trivially_copyable_v<FGPUDrivenInstanceDesc>
		&& std::is_trivially_copyable_v<FGPUDrivenViewDesc>
		&& std::is_trivially_copyable_v<FGPUDrivenFrameStats>
		&& std::is_trivially_copyable_v<FGPUDrivenBvhStats>
		&& std::is_trivially_copyable_v<FGPUDrivenStreamingStats>,
	"Every value that crosses the DLL boundary must stay trivially copyable");

static_assert(!std::is_polymorphic_v<FGPUDrivenInstanceDesc>
		&& !std::is_polymorphic_v<FGPUDrivenViewDesc>,
	"The instance / view values must stay vtable-free: a consumer memcpys them into its own batch");

static_assert(std::extent_v<decltype(FGPUDrivenViewDesc::FrustumPlanes)> == KGPUDrivenFrustumPlaneCount,
	"the frustum plane array is the contract the cull shader indexes");

} // namespace Maho
