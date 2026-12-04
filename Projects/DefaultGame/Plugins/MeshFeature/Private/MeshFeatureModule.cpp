/// @file
/// @brief Anonymous `MeshFeature.dll`: the DEFAULT GAME's 3D mesh pipeline, in two interchangeable forms
///        that share ONE set of shaders, uniforms and targets:
///
///          1. **`NanoMesh + GPUDriven` (the shipping default).** This feature registers an
///             `EGPUDrivenStageType::Gather` hook and, from inside `GPUDriven::SetupPassesForFrame`,
///             publishes the frame's REAL geometry as NanoMesh Cluster-LOD assets, its REAL albedo
///             textures as bindless materials, and its instances / view. `GPUDriven` then culls and draws
///             the whole scene with ONE multi-draw-indirect call. This feature records NO pass at all.
///          2. **The classic per-object path (`MeshFeature.DrawMeshes`).** One `DrawIndexed` per primitive
///             with a directional Lambert + hemisphere ambient + Blinn-Phong shader. It is the fallback
///             whenever `GPUDriven.dll` is absent, `NanoMesh.dll` produced nothing, or the switch is
///             turned off (`r.GPUDriven.Instances = 0` / `MAHO_GPU_DRIVEN=0`).
///
/// Why the GATHER hook (and not `SetupPasses`) publishes the scene: within `ERenderFeatureStage::Scene3D`
/// the renderer walks features in REGISTRATION order, which the module manager's topological sort decides
/// and which a hot reload reverses. Publishing from `SetupPasses` therefore has a one-frame (or worse,
/// whole-frame) latency whenever `GPUDriven` happens to be registered first. `GPUDriven` runs the `Gather`
/// hook at the TOP of its own `SetupPassesForFrame` -- before its `HasWork()` gate -- so the data a hook
/// publishes is drawn in the SAME frame, whatever the install order, and even from an empty scene.
///
/// Design constraints (architecture red lines):
///   - An INDEPENDENT anonymous plugin: it links NO plugin `.lib` (only the header-only `*.Interfaces`
///     targets), so `Render.dll` / `SceneMirror.dll` / `RHI.dll` / `GPUDriven.dll` / `NanoMesh.dll` appear
///     in no PE import table of it.
///   - It owns no task graph and no worker pool: it contributes ONE pass (or none) to the host's flat RDG.
///   - Per-slot uniform buffer (`ViewProj + CameraPos + LightDirectionAndAmbient`, 96 B) + 80 B push
///     constants (`Model + BaseColor`) stay inside the 128-byte Mobile push-constant floor.
///   - `FrontFace = Clockwise` because `IMath::Perspective` flips Y for Vulkan's Y-down NDC, which
///     mirrors screen-space winding of the outward-CCW built-in geometry; `CullMode = Back`.
///   - Full runtime hot-unplug/hot-plug: the `Gather` hook is UNREGISTERED and the plugin's instance table
///     CLEARED before this DLL unloads, so `GPUDriven` never calls into an unmapped image and never keeps
///     drawing ghost geometry.

#include <Core/Base/TypeToken.h>
#include <Core/Module/Module.h>
#include <Log/ILog.h>
#include <Math/IMath.h>
#include <RHI/IRHI.h>
#include <Config/IConfig.h>

#include <cstdlib>
#include <GPUDriven/IGPUDriven.h>
#include <GPUDriven/IGPUDrivenStage.h>
#include <Log/ILog.h>
#include <Render/IRender.h>
#include <RenderKit/IRenderKit.h>
#include <SceneMirror/ISceneMirror.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>
#include <string_view>
#include <type_traits>
#include <unordered_map>
#include <utility>
#include <vector>

namespace
{

/// @brief Per-feature ring ceiling; mirrors `KMaxRDGFrameSlots` without depending on Render internals.
inline constexpr std::size_t KMaxFeatureSlots = 16;

/// @brief `mat4 ViewProj` + `vec4 CameraPos` + `vec4 LightDirectionAndAmbient` == 96 bytes.
inline constexpr std::uint32_t KSceneUniformBytes = 96;

/// @brief `mat4 Model` + `vec4 BaseColor` == 80 bytes (well inside the 128-byte Mobile floor).
inline constexpr std::uint32_t KObjectPushConstantBytes = 80;

/// @brief Set 0 sampled-texture slot 0 the shader reads as `uAlbedoMap` (GLSL `binding = 4`).
inline constexpr std::uint32_t KAlbedoTextureSlot = 0;

/// @brief Below this alpha a primitive is drawn in the alpha-blended pass instead of the opaque one.
inline constexpr float KAlphaBlendThreshold = 0.999f;

/// @brief The bucket a translucent instance is classified into (`FGPUDrivenInstanceDesc::Bucket`).
///
/// A bucket is a RENDER STATE, not a material, so "translucent" is exactly what it is for: the plugin's
/// draw stage issues one `DrawIndexedIndirectCount` per bucket, which is the seam a per-bucket blend
/// pipeline plugs into without the CPU sorting the visible list.
inline constexpr std::uint32_t KTransparentBucket = 1u;

/// @brief The GPU-Driven instance ceiling the default game asks the plugin for.
///
/// A cluster-LOD asset expands to ONE INSTANCE PER CLUSTER, so the ceiling has to cover the clusters of a
/// whole level rather than its object count: 128k clusters is a few thousand props of an 8-level DAG.
inline constexpr std::uint32_t KProjectGPUDrivenInstances = 131072u;

/// @brief The GPU-Driven mesh-range ceiling (one range per CLUSTER, so this is a cluster budget).
inline constexpr std::uint32_t KProjectGPUDrivenRanges = 4096u;

/// @brief The normalized screen-space error the Cluster-LOD cut is asked for.
///
/// `0.005` is the plugin's own default and the value the mechanism was tuned at: near geometry stays
/// dense, far geometry halves away, and the cut is continuous (no popping) because the DAG's errors are
/// monotone by construction.
inline constexpr float KDefaultLodErrorThreshold = 0.005f;

/// @brief Set 0 binding 0: the per-slot scene uniform block shared by every draw in the frame.
struct FSceneUniform
{
	Maho::FMat4 ViewProj;
	Maho::FVec4 CameraPos;
	Maho::FVec4 LightDirectionAndAmbient; // xyz = unit vector TOWARDS the light, w = ambient strength
};

/// @brief Per-draw push constants.
struct FObjectPushConstants
{
	Maho::FMat4 Model;
	Maho::FVec4 BaseColor;
};

static_assert(sizeof(FSceneUniform) == KSceneUniformBytes,
	"FSceneUniform must stay exactly 96 bytes (mat4 + 2 * vec4, std140 friendly)");
static_assert(sizeof(FObjectPushConstants) == KObjectPushConstantBytes,
	"FObjectPushConstants must stay exactly 80 bytes (Mobile guarantees only 128)");
static_assert(std::is_trivially_copyable_v<FSceneUniform>
		&& std::is_trivially_copyable_v<FObjectPushConstants>,
	"uniform / push-constant payloads must be POD for a raw memcpy upload");

/// @brief Gribb-Hartmann frustum extraction for `FMat4`'s column-major `M * v` convention.
///
/// `FMat4::Perspective` maps `-Z` view space onto Vulkan's `z in [0, 1]`, so the `z_clip >= 0` plane is row 2
/// itself (not `row3 + row2`, which is the OpenGL `[-1, 1]` form) and the `z_clip <= w` plane is `row3 - row2`.
/// Under Reverse-Z those two are the FAR and NEAR planes respectively (the roles swap, the half-spaces do not),
/// which is why the same six planes remain exactly correct without a single arithmetic change. Every plane is
/// normalized to `{xyz = unit normal, w = d}` with "inside" being `dot(n, p) + d >= 0`, which is exactly the
/// convention `FGPUDrivenViewDesc::FrustumPlanes` documents.
///
/// The plugin's cull kernel tests `dot(plane.xyz, center) + plane.w < -radius` per plane, so publishing SIX
/// ZERO planes would silently disable frustum culling for every device: a plane of all zeros admits
/// everything.
void ExtractFrustumPlanes(const Maho::FMat4& Matrix,
	Maho::FVec4 (&OutPlanes)[Maho::KGPUDrivenFrustumPlaneCount]) noexcept
{
	const auto Row = [&Matrix](int Index)
	{
		return Maho::FVec4{ Matrix.At(0, Index), Matrix.At(1, Index), Matrix.At(2, Index),
			Matrix.At(3, Index) };
	};
	const Maho::FVec4 R0 = Row(0);
	const Maho::FVec4 R1 = Row(1);
	const Maho::FVec4 R2 = Row(2);
	const Maho::FVec4 R3 = Row(3);

	const auto Normalize = [](const Maho::FVec4& Plane)
	{
		const float Length = std::sqrt(Plane.X * Plane.X + Plane.Y * Plane.Y + Plane.Z * Plane.Z);
		if (!(Length > 1.0e-6f))
		{
			return Maho::FVec4{ 0.0f, 0.0f, 0.0f, 1.0f }; // admits everything, never a NaN plane
		}
		return Maho::FVec4{ Plane.X / Length, Plane.Y / Length, Plane.Z / Length, Plane.W / Length };
	};

	OutPlanes[0] = Normalize(Maho::FVec4{ R3.X + R0.X, R3.Y + R0.Y, R3.Z + R0.Z, R3.W + R0.W });
	OutPlanes[1] = Normalize(Maho::FVec4{ R3.X - R0.X, R3.Y - R0.Y, R3.Z - R0.Z, R3.W - R0.W });
	OutPlanes[2] = Normalize(Maho::FVec4{ R3.X + R1.X, R3.Y + R1.Y, R3.Z + R1.Z, R3.W + R1.W });
	OutPlanes[3] = Normalize(Maho::FVec4{ R3.X - R1.X, R3.Y - R1.Y, R3.Z - R1.Z, R3.W - R1.W });
	OutPlanes[4] = Normalize(R2);
	OutPlanes[5] = Normalize(Maho::FVec4{ R3.X - R2.X, R3.Y - R2.Y, R3.Z - R2.Z, R3.W - R2.W });
}

/// @brief The LONGEST of the three basis-vector lengths of `Matrix` (the uniform-scale magnitude).
///
/// A bound that ignores the transform's scale is wrong in both directions: a 10x-scaled prop is culled while
/// it still covers the screen, and a shrunk one keeps a bound far larger than its geometry.
[[nodiscard]] float MaxBasisLength(const Maho::FMat4& Matrix) noexcept
{
	const auto ColumnLength = [&Matrix](int Column)
	{
		const float X = Matrix.At(Column, 0);
		const float Y = Matrix.At(Column, 1);
		const float Z = Matrix.At(Column, 2);
		return std::sqrt(X * X + Y * Y + Z * Z);
	};
	return (std::max)(ColumnLength(0), (std::max)(ColumnLength(1), ColumnLength(2)));
}

/// @brief `true` when two published instances are IDENTICAL (the "nothing moved this frame" test).
///
/// Bit-exact on purpose: a transform that did not change is bit-identical, and an epsilon compare would let
/// a genuinely moving object be skipped once it drifted by less than the threshold.
[[nodiscard]] bool SameInstance(const Maho::FGPUDrivenInstanceDesc& A,
	const Maho::FGPUDrivenInstanceDesc& B) noexcept
{
	if (A.Tint.X != B.Tint.X || A.Tint.Y != B.Tint.Y || A.Tint.Z != B.Tint.Z || A.Tint.W != B.Tint.W
		|| A.BoundsCenter.X != B.BoundsCenter.X || A.BoundsCenter.Y != B.BoundsCenter.Y
		|| A.BoundsCenter.Z != B.BoundsCenter.Z || A.BoundsRadius != B.BoundsRadius
		|| A.MeshId != B.MeshId || A.UserData != B.UserData || A.Bucket != B.Bucket
		|| A.MaterialId != B.MaterialId)
	{
		return false;
	}
	for (int Column = 0; Column < 4; ++Column)
	{
		for (int Row = 0; Row < 4; ++Row)
		{
			if (A.Model.At(Column, Row) != B.Model.At(Column, Row))
			{
				return false;
			}
		}
	}
	return true;
}

/// @brief The packed cache key of an RHI texture handle (`Generation << 32 | Index`).
///
/// The generation is part of the key on purpose: a destroyed-and-recreated texture reuses the index but
/// bumps the generation, so a stale material can never be handed to the new texture.
[[nodiscard]] std::uint64_t TextureCacheKey(Maho::FRHITextureHandle Texture) noexcept
{
	return (static_cast<std::uint64_t>(Texture.Generation) << 32)
		| static_cast<std::uint64_t>(Texture.Index);
}

/// @brief Vertex stage: object transform + scene view-projection, world normal / tangent / colour
///        forwarded.
///
/// The four `in` locations are the `FLocalVertexFactory::Default` contract, 1:1 and in this exact
/// order -- position 0, normal 1, uv0 2, tangent 3 -- because the factory derives the pipeline's
/// attributes from `GetVertexAttributeLocation`. ALL FOUR are consumed (the tangent reaches the
/// fragment stage and re-orthogonalizes the shading normal), so no vertex input is declared and
/// dropped, which is what keeps the validation layer silent.
constexpr const char* KVertexShader = R"GLSL(#version 450

layout(location = 0) in vec3 InPosition;
layout(location = 1) in vec3 InNormal;
layout(location = 2) in vec2 InUV;
layout(location = 3) in vec4 InTangent;

layout(set = 0, binding = 0) uniform SceneUniformBlock
{
    mat4 ViewProj;
    vec4 CameraPos;
    vec4 LightDirectionAndAmbient;
} uScene;

layout(push_constant) uniform ObjectPushConstantBlock
{
    mat4 Model;
    vec4 BaseColor;
} uObject;

layout(location = 0) out vec3 vWorldPosition;
layout(location = 1) out vec3 vWorldNormal;
layout(location = 2) out vec4 vBaseColor;
layout(location = 3) out vec2 vUV;
layout(location = 4) out vec3 vWorldTangent;

void main()
{
    const mat3 NormalMatrix = mat3(uObject.Model);
    const vec4 WorldPosition = uObject.Model * vec4(InPosition, 1.0);
    vWorldPosition = WorldPosition.xyz;
    vWorldNormal   = normalize(NormalMatrix * InNormal);
    // xyz = tangent, w = bitangent handedness: the fragment stage rebuilds the tangent frame from
    // these two vectors, which is the whole reason the stream exists.
    vWorldTangent  = NormalMatrix * InTangent.xyz * InTangent.w;
    vBaseColor     = uObject.BaseColor;
    vUV            = InUV;
    gl_Position    = uScene.ViewProj * WorldPosition;
}
)GLSL";

/// @brief Fragment stage — the SAME lit model, now modulated by an optional albedo texture.
///
/// `uAlbedoMap` lives at `set = 0, binding = KMaxUniformBindings (4) + 0`, the Set 0 convention
/// `FRHIGraphicsPipelineDesc::SampledTextureBindingCount` + `IRHICommandList::BindSampledTexture` use.
/// Every draw binds SOMETHING here: a primitive without a texture gets the feature's 1x1 white texture,
/// so `Albedo == 1` and the lit result is bit-identical to the pre-texture shader.
constexpr const char* KFragmentShader = R"GLSL(#version 450

layout(location = 0) in vec3 vWorldPosition;
layout(location = 1) in vec3 vWorldNormal;
layout(location = 2) in vec4 vBaseColor;
layout(location = 3) in vec2 vUV;
layout(location = 4) in vec3 vWorldTangent;

layout(set = 0, binding = 0) uniform SceneUniformBlock
{
    mat4 ViewProj;
    vec4 CameraPos;
    vec4 LightDirectionAndAmbient;
} uScene;

layout(set = 0, binding = 4) uniform sampler2D uAlbedoMap;

layout(location = 0) out vec4 OutColor;

void main()
{
    const vec4  Albedo   = texture(uAlbedoMap, vUV);
    // Re-orthogonalize the shading normal against the interpolated tangent: for a mesh whose normal
    // and tangent are already perpendicular (every generated / Assimp-baked frame) this is the normal
    // itself, and a skewed tangent frame can no longer tilt the lighting.
    const vec3  Tangent  = normalize(vWorldTangent);
    const vec3  RawNormal = normalize(vWorldNormal);
    const vec3  OrthoDelta = RawNormal - Tangent * dot(RawNormal, Tangent);
    const vec3  Normal   = (length(OrthoDelta) > 1.0e-4) ? normalize(OrthoDelta) : RawNormal;
    const vec3  ToLight  = normalize(uScene.LightDirectionAndAmbient.xyz);
    const float Ambient  = uScene.LightDirectionAndAmbient.w;
    const vec3  Base     = vBaseColor.rgb * Albedo.rgb;

    const float LambertDiffuse = max(dot(Normal, ToLight), 0.0);
    // Hemisphere ambient: bright from above, darker from below, so silhouettes stay readable.
    const float Hemisphere = 0.5 + 0.5 * Normal.y;
    vec3 Color = Base * Ambient * (0.35 + 0.65 * Hemisphere) + Base * LambertDiffuse;

    const vec3  ToCamera    = normalize(uScene.CameraPos.xyz - vWorldPosition);
    const vec3  HalfVector  = normalize(ToLight + ToCamera);
    const float SpecularDot = pow(max(dot(Normal, HalfVector), 0.0), 48.0);
    Color += vec3(SpecularDot * 0.22);

    OutColor = vec4(clamp(Color, vec3(0.0), vec3(1.0)), vBaseColor.a * Albedo.a);
}
)GLSL";

/// @brief The anonymous `MeshFeature` module: `IModule` + `IRenderFeature` + one `IGPUDrivenStageHook`.
class FMeshFeatureModule final : public Maho::IModule, public Maho::IRenderFeature
{
public:
	// ── IModule ────────────────────────────────────────────────────────────────────────────

	bool Startup(Maho::FModuleContext& Context) override;
	void Shutdown(Maho::FModuleContext& Context) override;

	// ── IRenderFeature ─────────────────────────────────────────────────────────────────────

	[[nodiscard]] std::string_view GetName() const noexcept override { return "MeshFeature"; }

	bool InitializeResources(Maho::IRenderService& InRender, Maho::IRHI& InRHI) override;
	void ReleaseResources(Maho::IRHI& InRHI) override;
	void SetupPasses(Maho::IRDGBuilder& RDG, const Maho::FFrameAdvance& Adv) override;

	/// @brief The `Gather` specialization: it publishes the frame's real scene into `GPUDriven`.
	///
	/// It runs at the TOP of `GPUDriven::SetupPassesForFrame`, i.e. BEFORE the plugin decides whether it
	/// has any work. That is what makes the hand-off same-frame and install-order independent: this hook
	/// may take the scene from empty to drawable and the plugin draws it immediately afterwards.
	///
	/// The class holds a REFERENCE (not an owning pointer) to its module, and the module unregisters it
	/// before unloading: the vtable of this object lives in the DLL that is about to be unmapped.
	class FGatherHook final : public Maho::IGPUDrivenStageHook
	{
	public:
		explicit FGatherHook(FMeshFeatureModule& InOwner) : Owner(InOwner) {}

		[[nodiscard]] Maho::EGPUDrivenStageType GetStageType() const noexcept override
		{
			return Maho::EGPUDrivenStageType::Gather;
		}

		[[nodiscard]] std::string_view GetName() const noexcept override
		{
			return "MeshFeature.Gather";
		}

		bool OnStageResources(Maho::IRenderService&, Maho::IRHI&) override { return true; }
		void OnStageRelease(Maho::IRHI&) override {}

		void OnStageRecord(Maho::IRDGBuilder&, const Maho::FGPUDrivenFramePayload&) override
		{
			Owner.PublishFrameToGPUDriven();
		}

	private:
		FMeshFeatureModule& Owner;
	};

	FGatherHook GatherHook{ *this };

private:
	/// @brief `true` when the CVar / environment says this project renders through `GPUDriven`.
	///
	/// Precedence: `MAHO_GPU_DRIVEN` (a CI hook: `0` forces the classic path, anything else forces the
	/// plugin) over `r.GPUDriven.Instances` (the shipping switch, default `true`).
	[[nodiscard]] bool IsGPUDrivenRequested() const;

	/// @brief Resolves the plugin, brings it up and installs the `Gather` hook (idempotent).
	/// @return `true` when the plugin is ready AND this feature's hook occupies its `Gather` stage.
	[[nodiscard]] bool EnsureGPUDriven();

	/// @brief `true` while the cached service pointers still belong to the LIVE `GPUDriven` module.
	///
	/// `GPUDriven` is not one of this module's declared dependencies, so a host may unload it while this
	/// DLL stays installed. The service registry then answers `nullptr`; the cached pointers (and the
	/// hook registration they mirror) are stale and MUST be dropped without being dereferenced.
	[[nodiscard]] bool IsGPUDrivenAlive() const;

	/// @brief Removes the hook, clears the plugin's instance table and releases every nano mesh / material.
	///
	/// Order is a corollary of the hot-reload contract: the HOOK goes first (its vtable dies with this
	/// DLL), then `SetInstances({})` (the plugin must not keep drawing geometry nobody publishes), then
	/// the mesh ranges and the material ids.
	void ReleaseGPUDriven();

	/// @brief The `Gather` body: snapshot -> nano meshes -> materials -> instances -> view.
	void PublishFrameToGPUDriven();

	/// @brief Publishes `Snapshot`'s primitives (incremental when the layout is unchanged).
	/// @return `false` when nothing could be published (no snapshot / no plugin / no mesh at all).
	bool PublishInstances(const Maho::FRenderSceneSnapshot& Snapshot);

	/// @brief Publishes this frame's camera, frustum and targets (with `bClearTargets = false`).
	void PublishView(const Maho::FRenderSceneSnapshot& Snapshot);

	/// @brief Maps a `RenderKit` `MeshId` to a `GPUDriven` nano mesh handle, registering it on first use.
	///
	/// @return An INVALID handle when the kit has no Cluster-LOD asset for it (e.g. `NanoMesh.dll` is not
	///         installed), in which case the caller falls back to the built-in cube so no object is lost.
	[[nodiscard]] Maho::FGPUDrivenNanoMeshHandle ResolveNanoMesh(std::uint32_t MeshId);

	/// @brief The built-in cube the fallback path draws when a `MeshId` has no Cluster-LOD asset.
	[[nodiscard]] std::uint32_t ResolveFallbackMesh();

	/// @brief Maps an albedo texture to a bindless material id (`0` = the plugin's default material).
	[[nodiscard]] std::uint32_t ResolveMaterial(Maho::FRHITextureHandle Albedo);

	/// @brief Creates the two graphics pipelines from the compiled SPIR-V + the standard factory.
	///
	/// Called lazily from `SetupPasses` on the FALLBACK path: a feature is initialized while the renderer
	/// starts, which is BEFORE `RenderKit::Initialize` uploads the built-in meshes / registers the standard
	/// factory. A missing geometry therefore DEFERS the pipeline instead of failing the feature.
	[[nodiscard]] bool CreatePipelines();

	Maho::IRenderService*                     Render = nullptr;
	Maho::IRHI*                               RHI    = nullptr;
	/// @brief Opaque pipeline (`bAlphaBlend = false`) and its alpha-blended twin (depth write off).
	Maho::FRHIPipelineHandle                  Pipeline{};
	Maho::FRHIPipelineHandle                  BlendPipeline{};
	/// @brief 1x1 white `R8G8B8A8_UNorm` fallback, so every draw binds a real sampler.
	Maho::FRHITextureHandle                   WhiteTexture{};
	/// @brief The vertex-binding policy of this feature (`GetRenderKit()->GetLocalVertexFactory()`;
	///        owned by `RenderKit.dll`, so it outlives every feature and is never destroyed here).
	const Maho::IVertexFactory*               VertexFactoryPtr = nullptr;
	/// @brief The compiled shader modules, kept so a DEFERRED pipeline can still be created later.
	std::vector<std::uint32_t>                VertexSpirv;
	std::vector<std::uint32_t>                FragmentSpirv;
	std::array<Maho::FRHIBufferHandle, KMaxFeatureSlots> SceneUniformBuffers{};
	std::size_t                               SlotCount = 0;
	bool                                      bResourcesReady = false;

	// ── The GPU-Driven hand-off ────────────────────────────────────────────────────────────

	/// @brief The plugin's service surface (`nullptr` while the classic path owns the frame).
	Maho::IGPUDrivenService*                Driven    = nullptr;
	Maho::IGPUDrivenStageRegistry*          Stages    = nullptr;
	Maho::IGPUDrivenMaterialRegistry*       Materials = nullptr;

	/// @brief `true` while `GatherHook` really occupies the plugin's `Gather` stage.
	bool                                    bHookRegistered = false;

	/// @brief `RenderKit` `MeshId` -> the plugin's cluster-run handle (one range per cluster).
	std::unordered_map<std::uint32_t, Maho::FGPUDrivenNanoMeshHandle> RegisteredNanoMeshes;

	/// @brief Packed albedo texture handle -> bindless material id (one material per distinct texture).
	std::unordered_map<std::uint64_t, std::uint32_t> TextureMaterialCache;

	/// @brief The plain-pool cube a mesh without a Cluster-LOD asset falls back to.
	std::uint32_t                           FallbackMeshId   = Maho::KGPUDrivenInvalidMeshId;
	bool                                    bFallbackRegistered = false;

	/// @brief Last frame's published instance list (the incremental-publish comparison baseline).
	std::vector<Maho::FGPUDrivenInstanceDesc> LastPublishedInstances;

	/// @brief One-shot diagnostics, so a headless run can prove which renderer really took the frame.
	bool                                    bGPUDrivenHandoffLogged = false;
	bool                                    bFallbackLogged        = false;
};

bool FMeshFeatureModule::Startup(Maho::FModuleContext& Context)
{
	(void)Context;

	Maho::IRenderService* RenderService = Maho::GetRenderService();
	if (RenderService == nullptr)
	{
		MAHO_LOG_ERROR("MeshFeature", "the IRenderService is absent (Render must be installed first)");
		return false;
	}

	// The shipping switch is registered HERE so it exists before the first frame and before any tool
	// reads it: ONE variable decides between the Cluster-LOD multi-draw and the classic per-object path.
	if (Maho::ICVarRegistry* CVars = Maho::GetCVarRegistry())
	{
		(void)CVars->RegisterBool("r.GPUDriven.Instances", true,
			"Render static meshes through NanoMesh cluster LOD + GPUDriven's multi-draw instead of "
			"MeshFeature's per-object pass");
	}

	if (!RenderService->RegisterFeature(this))
	{
		MAHO_LOG_ERROR("MeshFeature", "RegisterFeature was rejected by the renderer");
		return false;
	}

	MAHO_LOG_INFO("MeshFeature", "anonymous mesh feature registered (features={})",
		RenderService->GetFeatureCount());
	return true;
}

void FMeshFeatureModule::Shutdown(Maho::FModuleContext& ModuleContext)
{
	(void)ModuleContext;

	// The module manager uninstalls dependents first, so Render is still alive here. Both paths release
	// the GPU objects before this DLL is unloaded.
	if (Maho::IRenderService* RenderService = Maho::GetRenderService())
	{
		(void)RenderService->UnregisterFeature(this);
	}
	else if (RHI != nullptr)
	{
		ReleaseResources(*RHI);
	}

	MAHO_LOG_INFO("MeshFeature", "anonymous mesh feature shut down");
}

bool FMeshFeatureModule::IsGPUDrivenRequested() const
{
	// The environment override is a CI / A/B hook, checked FIRST so a headless run can force either
	// renderer without editing a project ini (`_dupenv_s` because MSVC deprecates `getenv`).
	char*  Value  = nullptr;
	size_t Length = 0;
	if (_dupenv_s(&Value, &Length, "MAHO_GPU_DRIVEN") == 0 && Value != nullptr)
	{
		const bool bDisabled = (Value[0] == '0' && Value[1] == '\0');
		free(Value);
		return !bDisabled;
	}

	const Maho::ICVarRegistry* CVars = Maho::GetCVarRegistry();
	const Maho::IConsoleVariable* Var =
		(CVars != nullptr) ? CVars->Find("r.GPUDriven.Instances") : nullptr;
	return (Var != nullptr) && Var->GetBool();
}

bool FMeshFeatureModule::IsGPUDrivenAlive() const
{
	return Driven != nullptr && Maho::GetGPUDriven() == Driven;
}

bool FMeshFeatureModule::EnsureGPUDriven()
{
	if (!bResourcesReady || Render == nullptr)
	{
		return false;
	}
	if (Driven != nullptr && !IsGPUDrivenAlive())
	{
		// The plugin was unloaded while this module stayed installed. Its `Shutdown` already wiped the
		// hook table (so `Gather` can never fire again), which means nothing here may be dereferenced:
		// the bookkeeping is dropped WITHOUT touching the dead service.
		MAHO_LOG_WARN("MeshFeature",
			"GPUDriven.dll was unloaded under the mesh feature: dropping the hand-off state");
		bHookRegistered = false;
		RegisteredNanoMeshes.clear();
		TextureMaterialCache.clear();
		LastPublishedInstances.clear();
		FallbackMeshId      = Maho::KGPUDrivenInvalidMeshId;
		bFallbackRegistered = false;
		Driven    = nullptr;
		Stages    = nullptr;
		Materials = nullptr;
	}
	if (Driven != nullptr && bHookRegistered)
	{
		return true;
	}

	// A missing plugin / a switched-off CVar is NOT an error: the classic pass below owns the frame and
	// the picture is identical apart from the number of draw calls.
	if (!IsGPUDrivenRequested())
	{
		return false;
	}

	Maho::IGPUDrivenService* const Service = Maho::GetGPUDriven();
	Maho::IGPUDrivenStageRegistry* const Registry = Maho::GetGPUDrivenStageRegistry();
	if (Service == nullptr || Registry == nullptr)
	{
		return false;
	}

	// The project owns the capacity decision (it knows its scene), so the first frame that asks for the
	// plugin is what brings it up. `Initialize` is idempotent and survives a hot reload of THIS DLL.
	if (!Service->IsInitialized()
		&& !Service->Initialize(KProjectGPUDrivenInstances, KProjectGPUDrivenRanges))
	{
		MAHO_LOG_WARN("MeshFeature", "GPUDriven::Initialize failed; keeping the classic draw path");
		return false;
	}
	Service->SetLodErrorThreshold(KDefaultLodErrorThreshold);

	if (!bHookRegistered)
	{
		const Maho::EGPUDrivenHookResult Result = Registry->RegisterHook(GatherHook);
		if (Result != Maho::EGPUDrivenHookResult::Accepted)
		{
			MAHO_LOG_WARN("MeshFeature",
				"the Gather hook was rejected (result={}); keeping the classic draw path",
				static_cast<int>(Result));
			return false;
		}
		bHookRegistered = true;
	}

	Driven    = Service;
	Stages    = Registry;
	Materials = Maho::GetGPUDrivenMaterialRegistry();
	return true;
}

void FMeshFeatureModule::ReleaseGPUDriven()
{
	// A plugin that was already unloaded owns none of these pointers any more: releasing through them
	// would be a use-after-unload, and its own `Shutdown` has already wiped the hook table and the
	// resident scene. Only the CPU-side bookkeeping is cleared in that case.
	const bool bAlive = IsGPUDrivenAlive();

	// 1) The HOOK first: its vtable lives in this DLL, and `GPUDriven` must never call into an image the
	//    module manager is about to unmap. `UnregisterHook` also makes the frame-static table safe.
	if (bHookRegistered && bAlive && Stages != nullptr)
	{
		(void)Stages->UnregisterHook(GatherHook);
	}
	bHookRegistered = false;

	if (bAlive && Driven != nullptr)
	{
		// 2) No ghost geometry: the plugin keeps drawing whatever its resident table holds, so an
		//    unplugged publisher must clear it explicitly instead of leaving the last frame's scene up.
		Driven->SetInstances({});

		// 3) Every cluster run and the fallback window go back to the pool, so a hot re-plug starts from
		//    the same footprint as a cold start (the sub-allocators merge the released windows).
		for (const auto& Entry : RegisteredNanoMeshes)
		{
			(void)Driven->UnregisterNanoMesh(Entry.second);
		}
		if (bFallbackRegistered && FallbackMeshId != Maho::KGPUDrivenInvalidMeshId)
		{
			(void)Driven->UnregisterMesh(FallbackMeshId);
		}
	}
	RegisteredNanoMeshes.clear();

	if (bAlive && Materials != nullptr)
	{
		// 4) The bindless albedo slots belong to the materials, so releasing the ids releases them.
		for (const auto& Entry : TextureMaterialCache)
		{
			Materials->UnregisterMaterial(Entry.second);
		}
	}
	TextureMaterialCache.clear();

	FallbackMeshId       = Maho::KGPUDrivenInvalidMeshId;
	bFallbackRegistered  = false;
	LastPublishedInstances.clear();
	Driven    = nullptr;
	Stages    = nullptr;
	Materials = nullptr;
}

bool FMeshFeatureModule::InitializeResources(Maho::IRenderService& InRender, Maho::IRHI& InRHI)
{
	// Re-initialization after a hot re-plug: drop whatever a previous instance left behind.
	ReleaseResources(InRHI);

	Render = &InRender;
	RHI    = &InRHI;

	if (!Render->CompileGlslToSpirv(KVertexShader, false, VertexSpirv))
	{
		MAHO_LOG_ERROR("MeshFeature", "vertex shader compilation failed");
		return false;
	}
	if (!Render->CompileGlslToSpirv(KFragmentShader, true, FragmentSpirv))
	{
		MAHO_LOG_ERROR("MeshFeature", "fragment shader compilation failed");
		return false;
	}

	// 1x1 white fallback albedo: `UploadTexture` with the default region (Extent == {0,0,0}) uploads the
	// WHOLE mip, which for a 1x1 texture is exactly the one texel below.
	Maho::FRHITextureDesc WhiteDesc{};
	WhiteDesc.Width     = 1;
	WhiteDesc.Height    = 1;
	WhiteDesc.MipLevels = 1;
	WhiteDesc.Format    = Maho::ERHIFormat::R8G8B8A8_UNorm;
	WhiteDesc.Usage     = Maho::ERHITextureUsage::Sampled | Maho::ERHITextureUsage::TransferDst;
	WhiteDesc.DebugName = "MeshFeature.White";
	WhiteTexture        = RHI->CreateTexture(WhiteDesc);
	if (!WhiteTexture.IsValid())
	{
		MAHO_LOG_ERROR("MeshFeature", "1x1 white fallback texture creation failed");
		ReleaseResources(InRHI);
		return false;
	}
	const std::byte WhiteTexel[4] = { std::byte{ 0xFF }, std::byte{ 0xFF }, std::byte{ 0xFF },
		std::byte{ 0xFF } };
	if (!RHI->UploadTexture(WhiteTexture, std::span<const std::byte>(WhiteTexel, 4)))
	{
		MAHO_LOG_ERROR("MeshFeature", "1x1 white fallback texture upload failed");
		ReleaseResources(InRHI);
		return false;
	}

	const std::size_t FramesInFlight = Render->GetFramesInFlight();
	SlotCount = (std::max)(std::size_t{ 1 }, (std::min)(FramesInFlight, KMaxFeatureSlots));

	for (std::size_t Slot = 0; Slot < SlotCount; ++Slot)
	{
		Maho::FRHIBufferDesc UniformDesc{};
		UniformDesc.SizeBytes = KSceneUniformBytes;
		UniformDesc.Usage     = Maho::ERHIBufferUsage::Uniform;
		// Persistently mapped: the execute body writes the uniform block directly, with no staging copy
		// and no lock. `Render::BuildFrame` already waited this slot's fence, so no GPU read is in flight.
		UniformDesc.Memory    = Maho::ERHIMemoryUsage::CpuToGpu;
		UniformDesc.DebugName = "MeshFeature.SceneUniform";
		SceneUniformBuffers[Slot] = RHI->CreateBuffer(UniformDesc);
		if (!SceneUniformBuffers[Slot].IsValid())
		{
			MAHO_LOG_ERROR("MeshFeature", "per-slot scene uniform buffer creation failed (slot={})", Slot);
			ReleaseResources(InRHI);
			return false;
		}
	}

	bResourcesReady = true;

	// Install the `Gather` hook NOW (not on the first frame): from the very first `BuildFrame` the plugin
	// sees this feature's data inside its own setup, so there is no first-frame delay to explain away.
	if (EnsureGPUDriven())
	{
		MAHO_LOG_INFO("MeshFeature",
			"GPU-Driven pipeline armed: NanoMesh cluster LOD + one multi-draw (lodError={})",
			KDefaultLodErrorThreshold);
	}
	else
	{
		MAHO_LOG_INFO("MeshFeature", "classic per-object draw path armed (GPUDriven unavailable or off)");
	}

	// A pipeline needs the standard factory AND at least one uploaded geometry. When the render kit has
	// not initialized yet (the normal order: `Render->Initialize` runs feature init, then
	// `RenderKit->Initialize` registers the factory / uploads the meshes) this defers to the first frame.
	if (!CreatePipelines())
	{
		MAHO_LOG_INFO("MeshFeature",
			"pipelines deferred until RenderKit is initialized ({} ring slots, push constants {} B)",
			SlotCount, KObjectPushConstantBytes);
	}
	return true;
}

bool FMeshFeatureModule::CreatePipelines()
{
	if (Render == nullptr || RHI == nullptr || !bResourcesReady)
	{
		return false;
	}
	if (Pipeline.IsValid() && BlendPipeline.IsValid())
	{
		return true;
	}

	const Maho::IRenderKitService* const Kit = Maho::GetRenderKit();
	const Maho::IVertexFactory* const VertexFactory = (Kit != nullptr) ? Kit->GetLocalVertexFactory()
		: Render->FindVertexFactory(Maho::TypeToken<Maho::FLocalVertexFactoryTag>());
	if (VertexFactory == nullptr)
	{
		return false;
	}
	VertexFactoryPtr = VertexFactory;

	const Maho::FMeshGeometry SampleGeometry = Render->GetMeshGeometry(0);
	if (!SampleGeometry.IsValid())
	{
		return false;
	}

	Maho::FVertexInputLayout InputLayout;
	if (!VertexFactory->BuildInputLayout(SampleGeometry, Maho::EVertexFactoryPassType::Default,
			InputLayout)
		|| InputLayout.Bindings.empty() || InputLayout.Attributes.empty())
	{
		MAHO_LOG_ERROR("MeshFeature", "vertex factory '{}' produced an empty Default layout",
			VertexFactory->GetName());
		return false;
	}

	Maho::FRHIGraphicsPipelineDesc PipelineDesc{};
	PipelineDesc.VertexSpirv         = VertexSpirv;
	PipelineDesc.FragmentSpirv       = FragmentSpirv;
	PipelineDesc.VertexBindings      = InputLayout.Bindings;
	PipelineDesc.VertexAttributes    = InputLayout.Attributes;
	PipelineDesc.ColorFormat         = (Kit != nullptr) ? Kit->GetSceneColorFormat()
		: Maho::ERHIFormat::R8G8B8A8_UNorm;
	PipelineDesc.DepthFormat         = (Kit != nullptr) ? Kit->GetSceneDepthFormat()
		: Maho::ERHIFormat::D32_SFloat;
	PipelineDesc.PushConstantBytes   = KObjectPushConstantBytes;
	PipelineDesc.UniformBindingCount = 1;
	// One sampled texture (the albedo map) => Set 0 = { binding 0: UBO, binding 4: sampler }.
	PipelineDesc.SampledTextureBindingCount = 1;
	PipelineDesc.bDepthTest          = true;
	PipelineDesc.bDepthWrite         = true;
	// Reverse-Z: the near plane is 1.0 and the far plane is 0.0, so "closer" means GREATER.
	PipelineDesc.DepthCompareOp      = Maho::ERHICompareOp::Greater;
	PipelineDesc.CullMode            = Maho::ERHICullMode::Back;
	// `IMath::Perspective` flips Y for Vulkan, which mirrors screen-space winding: the outward-CCW
	// geometry therefore appears CLOCKWISE in NDC.
	PipelineDesc.FrontFace           = Maho::ERHIFrontFace::Clockwise;
	PipelineDesc.bAlphaBlend         = false;
	PipelineDesc.DebugName           = "MeshFeature.Lambert";

	Pipeline = Render->GetOrCreateGraphicsPipeline(PipelineDesc);
	if (!Pipeline.IsValid())
	{
		MAHO_LOG_ERROR("MeshFeature", "3D graphics pipeline creation failed");
		Pipeline = {};
		return false;
	}

	// The alpha-blended twin: same shader / layout, standard `SrcAlpha / OneMinusSrcAlpha` blending and
	// no depth write, so translucent surfaces never occlude what is behind them. It is a SECOND cache
	// entry on purpose -- that is what proves `SampledTextureBindingCount` / `bAlphaBlend` are part of
	// the PSO key instead of collapsing onto the opaque pipeline.
	PipelineDesc.bDepthWrite = false;
	PipelineDesc.bAlphaBlend = true;
	PipelineDesc.DebugName   = "MeshFeature.LambertTransparent";
	BlendPipeline            = Render->GetOrCreateGraphicsPipeline(PipelineDesc);
	if (!BlendPipeline.IsValid())
	{
		MAHO_LOG_ERROR("MeshFeature", "alpha-blended 3D pipeline creation failed");
		BlendPipeline = {};
		return false;
	}

	MAHO_LOG_INFO("MeshFeature", "pipelines ready (factory '{}', {} ring slots)", VertexFactory->GetName(),
		SlotCount);
	return true;
}

void FMeshFeatureModule::ReleaseResources(Maho::IRHI& InRHI)
{
	// The GPU-Driven hand-off goes FIRST and in its documented order (hook -> instances -> meshes ->
	// materials), because the plugin is a SEPARATE DLL that outlives this one.
	ReleaseGPUDriven();

	for (Maho::FRHIBufferHandle& Buffer : SceneUniformBuffers)
	{
		if (Buffer.IsValid())
		{
			InRHI.DestroyBuffer(Buffer);
		}
		Buffer = {};
	}

	if (WhiteTexture.IsValid())
	{
		InRHI.DestroyTexture(WhiteTexture);
	}
	WhiteTexture = {};

	// The pipelines are CACHED BY THE RENDERER (`GetOrCreateGraphicsPipeline`): they survive a hot reload
	// and are released in `IRenderService::Shutdown`, so this feature never destroys them.
	Pipeline         = {};
	BlendPipeline    = {};
	VertexSpirv.clear();
	FragmentSpirv.clear();
	SlotCount        = 0;
	bResourcesReady  = false;
	Render           = nullptr;
	RHI              = nullptr;
	VertexFactoryPtr = nullptr;
	LastPublishedInstances.clear();
	bGPUDrivenHandoffLogged = false;
	bFallbackLogged         = false;
}

Maho::FGPUDrivenNanoMeshHandle FMeshFeatureModule::ResolveNanoMesh(std::uint32_t MeshId)
{
	if (Driven == nullptr || MeshId == Maho::KInvalidMeshId)
	{
		return {};
	}
	if (const auto Existing = RegisteredNanoMeshes.find(MeshId); Existing != RegisteredNanoMeshes.end())
	{
		return Existing->second;
	}

	// The kit owns the cooked asset and answers `nullptr` for a mesh it never built (a `NanoMesh.dll`-less
	// process, or a `MeshId` whose upload has not happened yet). A miss is simply retried next frame: the
	// asset arrives with its upload, and caching the miss would pin the fallback cube forever.
	const Maho::IRenderKitService* const Kit = Maho::GetRenderKit();
	if (Kit == nullptr)
	{
		return {};
	}
	const std::shared_ptr<const Maho::FNanoMeshAsset> Asset = Kit->GetMeshNanoAsset(MeshId);
	if (Asset == nullptr || !Asset->IsValid())
	{
		return {};
	}

	const Maho::FGPUDrivenNanoMeshHandle Handle = Driven->RegisterNanoMesh(*Asset);
	if (!Handle.IsValid())
	{
		return {};
	}
	RegisteredNanoMeshes.emplace(MeshId, Handle);
	return Handle;
}

std::uint32_t FMeshFeatureModule::ResolveFallbackMesh()
{
	if (bFallbackRegistered)
	{
		return FallbackMeshId;
	}
	if (Driven == nullptr)
	{
		return Maho::KGPUDrivenInvalidMeshId;
	}

	// The one remaining hand-written mesh: the neutral stand-in for a `MeshId` whose Cluster-LOD asset
	// does not exist. It is NOT the scene's geometry any more -- every real mesh goes through NanoMesh --
	// it only guarantees that an object the renderer knows about is never silently dropped.
	static const Maho::FVec3 CubePositions[8] = {
		{ -0.5f, -0.5f, -0.5f }, { 0.5f, -0.5f, -0.5f }, { 0.5f, 0.5f, -0.5f }, { -0.5f, 0.5f, -0.5f },
		{ -0.5f, -0.5f, 0.5f }, { 0.5f, -0.5f, 0.5f }, { 0.5f, 0.5f, 0.5f }, { -0.5f, 0.5f, 0.5f } };
	static const Maho::FVec3 CubeNormals[8] = {
		{ 0.0f, 0.0f, -1.0f }, { 0.0f, 0.0f, -1.0f }, { 0.0f, 0.0f, 1.0f }, { 0.0f, 0.0f, 1.0f },
		{ -1.0f, 0.0f, 0.0f }, { 1.0f, 0.0f, 0.0f }, { 1.0f, 0.0f, 0.0f }, { -1.0f, 0.0f, 0.0f } };
	static const Maho::FVec2 CubeUVs[8] = {
		{ 0.0f, 0.0f }, { 1.0f, 0.0f }, { 1.0f, 1.0f }, { 0.0f, 1.0f },
		{ 0.0f, 0.0f }, { 1.0f, 0.0f }, { 1.0f, 1.0f }, { 0.0f, 1.0f } };
	static const std::uint32_t CubeIndices[36] = {
		0, 1, 2, 0, 2, 3, 4, 6, 5, 4, 7, 6, 0, 4, 5, 0, 5, 1,
		3, 2, 6, 3, 6, 7, 0, 3, 7, 0, 7, 4, 1, 5, 6, 1, 6, 2 };

	Maho::FGPUDrivenMeshDesc MeshDesc{};
	MeshDesc.Positions = std::span<const Maho::FVec3>(CubePositions, 8);
	MeshDesc.Normals   = std::span<const Maho::FVec3>(CubeNormals, 8);
	MeshDesc.UV0       = std::span<const Maho::FVec2>(CubeUVs, 8);
	MeshDesc.Indices   = std::span<const std::uint32_t>(CubeIndices, 36);
	MeshDesc.DebugName = "MeshFeature.FallbackCube";
	FallbackMeshId     = Driven->RegisterMesh(MeshDesc);
	if (FallbackMeshId == Maho::KGPUDrivenInvalidMeshId)
	{
		return Maho::KGPUDrivenInvalidMeshId;
	}
	bFallbackRegistered = true;
	return FallbackMeshId;
}

std::uint32_t FMeshFeatureModule::ResolveMaterial(Maho::FRHITextureHandle Albedo)
{
	// `0` is the plugin's built-in default material: a white, untextured surface. It is exactly what a
	// primitive without an albedo map needs, and it keeps the tint path (`Template.Tint`) intact.
	if (Materials == nullptr || !Albedo.IsValid())
	{
		return 0u;
	}

	const std::uint64_t Key = TextureCacheKey(Albedo);
	if (const auto Existing = TextureMaterialCache.find(Key); Existing != TextureMaterialCache.end())
	{
		return Existing->second;
	}

	Maho::FGPUDrivenMaterialDesc Desc{};
	// WHITE base colour on purpose: the texture IS the albedo, and the per-object `Tint` multiplies on
	// top of it. Baking a colour into the material would make every object sharing the texture share
	// that colour too.
	Desc.BaseColor = Maho::FVec4{ 1.0f, 1.0f, 1.0f, 1.0f };
	Desc.Albedo    = Albedo;
	Desc.Sampler   = Maho::ERHISamplerType::LinearRepeat;
	Desc.DebugName = "MeshFeature.Albedo";
	const std::uint32_t MaterialId = Materials->RegisterMaterial(Desc);
	if (MaterialId == Maho::KGPUDrivenInvalidMaterialId)
	{
		return 0u;
	}
	TextureMaterialCache.emplace(Key, MaterialId);
	return MaterialId;
}

bool FMeshFeatureModule::PublishInstances(const Maho::FRenderSceneSnapshot& Snapshot)
{
	if (Driven == nullptr)
	{
		return false;
	}

	std::vector<Maho::FGPUDrivenInstanceDesc> Instances;
	Instances.reserve(Snapshot.Primitives.size());
	std::size_t NanoMeshObjects = 0;
	std::size_t FallbackObjects = 0;

	for (const Maho::FRenderPrimitive& Primitive : Snapshot.Primitives)
	{
		Maho::FGPUDrivenInstanceDesc Template{};
		Template.Model        = Primitive.ObjectMatrix;
		Template.Tint         = Primitive.BaseColor;
		Template.Bucket       = (Primitive.BaseColor.W < KAlphaBlendThreshold) ? KTransparentBucket : 0u;
		Template.UserData     = Primitive.EntityIndex;
		Template.MaterialId   = ResolveMaterial(Primitive.AlbedoTexture);
		Template.BoundsCenter = Maho::FVec3{ Primitive.ObjectMatrix.At(3, 0),
			Primitive.ObjectMatrix.At(3, 1), Primitive.ObjectMatrix.At(3, 2) };

		// THE REAL MESH: one instance per CLUSTER of the object's own Cluster-LOD asset, each carrying
		// the cluster's exact world-space bound. `AppendNanoMeshInstances` derives both the `MeshId` (the
		// cluster's range) and the bounds, so nothing about the shape is assumed here.
		const Maho::FGPUDrivenNanoMeshHandle Handle = ResolveNanoMesh(Primitive.MeshId);
		if (Handle.IsValid())
		{
			Driven->AppendNanoMeshInstances(Handle, Template, Instances);
			++NanoMeshObjects;
			continue;
		}

		// SAFE FALLBACK: the kit never built this `MeshId` (no `NanoMesh.dll`, or an upload in flight), so
		// the object is drawn as the neutral cube instead of disappearing from the scene.
		const std::uint32_t Fallback = ResolveFallbackMesh();
		if (Fallback == Maho::KGPUDrivenInvalidMeshId)
		{
			continue;
		}
		Template.MeshId = Fallback;
		// The cube's half-DIAGONAL times the transform's own scale: a bound that ignores the scale culls
		// a 10x prop while it still covers the screen (and over-bounds a shrunk one).
		Template.BoundsRadius = 0.87f * MaxBasisLength(Primitive.ObjectMatrix);
		Instances.push_back(Template);
		++FallbackObjects;
	}

	// INCREMENTAL publish. `SetInstances` is the level-load path: it republishes the whole table, which
	// resets every ring slot's resident scene. A steady frame that moved ten objects must instead publish
	// ten rows, so the GPU scene keeps its residency and the scatter uploads only the changed rows.
	if (Instances.size() != LastPublishedInstances.size())
	{
		Driven->SetInstances(Instances);
		LastPublishedInstances = Instances;
	}
	else
	{
		std::vector<Maho::FGPUDrivenInstanceUpdate> Updates;
		for (std::size_t Index = 0; Index < Instances.size(); ++Index)
		{
			if (SameInstance(LastPublishedInstances[Index], Instances[Index]))
			{
				continue;
			}
			Maho::FGPUDrivenInstanceUpdate Update{};
			Update.Index    = static_cast<std::uint32_t>(Index);
			Update.Instance = Instances[Index];
			Updates.push_back(Update);
		}
		if (!Updates.empty())
		{
			Driven->UpdateInstances(Updates);
			LastPublishedInstances = Instances;
		}
	}

	if (!bGPUDrivenHandoffLogged && !Instances.empty())
	{
		bGPUDrivenHandoffLogged = true;
		MAHO_LOG_WARN("MeshFeature",
			"GPU-Driven took the frame: {} objects as {} cluster instances ({} nano meshes, {} fallbacks)",
			Snapshot.Primitives.size(), Instances.size(), NanoMeshObjects, FallbackObjects);
	}
	else if (FallbackObjects > 0 && !bFallbackLogged)
	{
		bFallbackLogged = true;
		MAHO_LOG_WARN("MeshFeature",
			"{} object(s) had no Cluster-LOD asset and fell back to the built-in cube", FallbackObjects);
	}
	return !Instances.empty();
}

void FMeshFeatureModule::PublishView(const Maho::FRenderSceneSnapshot& Snapshot)
{
	if (Driven == nullptr)
	{
		return;
	}

	// The aspect ratio belongs to the RENDER TARGET, and `RenderKit`'s `Setup` stage has already sized and
	// cleared it this frame (the `Setup` stage always runs before `Scene3D`), so its extent is this
	// frame's valid answer.
	const Maho::IRenderKitService* const Kit = Maho::GetRenderKit();
	const Maho::FRHIExtent2D Extent = (Kit != nullptr) ? Kit->GetRenderExtent() : Maho::FRHIExtent2D{};
	const float Aspect = (Extent.Height == 0u)
		? 1.0f
		: static_cast<float>(Extent.Width) / static_cast<float>(Extent.Height);
	const Maho::FRenderCamera& Camera = Snapshot.Camera;

	Maho::FGPUDrivenViewDesc View{};
	View.ViewProj = Maho::FMat4::Perspective(Camera.FovYRadians, Aspect, Camera.NearZ, Camera.FarZ)
		* Camera.ViewMatrix;
	// The six inward planes the cull kernel tests: publishing zeros would silently disable frustum
	// culling for every device (an all-zero plane admits everything).
	ExtractFrustumPlanes(View.ViewProj, View.FrustumPlanes);
	View.CameraPos = Camera.Position;
	View.LightDir  = Maho::FVec3{ 0.35f, 0.85f, 0.40f }.Normalized();
	View.ColorTargetName = Maho::KRTScene3DColor;
	View.DepthTargetName = Maho::KRTScene3DDepth;
	// KEEP THE PROJECT'S BACKPLATE: `RenderKit.SceneClearPass` (the `Setup` stage) already cleared both
	// targets with `KDefaultSceneClearColor` (the deep blue-grey game backdrop). Clearing again here would
	// replace it with opaque black and destroy the "scene over a known backdrop" property an agent's frame
	// capture relies on.
	View.bClearTargets = false;
	Driven->SetView(View);
}

void FMeshFeatureModule::PublishFrameToGPUDriven()
{
	if (!bResourcesReady || Driven == nullptr)
	{
		return;
	}
	Maho::ISceneMirror* const Mirror = Maho::GetSceneMirror();
	if (Mirror == nullptr)
	{
		return;
	}
	// Immutable snapshot handoff: an atomic `shared_ptr<const T>` publish, so no lock and no tearing.
	// The gather runs on the frame thread, inside `GPUDriven`'s own setup, so this is the NEWEST snapshot.
	const std::shared_ptr<const Maho::FRenderSceneSnapshot> Snapshot = Mirror->AcquireLatestSnapshot();
	if (!Snapshot)
	{
		return;
	}
	if (!PublishInstances(*Snapshot))
	{
		return;
	}
	PublishView(*Snapshot);
}

void FMeshFeatureModule::SetupPasses(Maho::IRDGBuilder& RDG, const Maho::FFrameAdvance& Adv)
{
	(void)Adv;

	if (!bResourcesReady || Render == nullptr)
	{
		return;
	}

	// Resolve the plugin / the switch on EVERY frame: a hot-unplugged `GPUDriven` (or a CVar flipped at
	// run time) must fall back to the classic pass on the very next frame instead of leaving the target
	// cleared and empty.
	if (EnsureGPUDriven())
	{
		// The scene was published from inside `GPUDriven::SetupPassesForFrame` (the `Gather` hook), which
		// runs BEFORE the plugin's `HasWork()` gate -- same frame, whatever the registration order. Adding
		// our own pass here would draw the scene a second time, so this feature contributes NOTHING and the
		// plugin's `GPUDriven.Draw.*` nodes are the 3D pass of the frame.
		return;
	}

	// The first frame after `RenderKit::Initialize`: the factory / geometry exist now, so the deferred
	// pipeline is created here (once; later frames take the `IsValid()` fast path).
	if (!CreatePipelines())
	{
		return;
	}

	const Maho::FRDGTextureHandle ColorHandle = RDG.ImportRenderTarget(Maho::KRTScene3DColor);
	const Maho::FRDGTextureHandle DepthHandle = RDG.ImportRenderTarget(Maho::KRTScene3DDepth);
	// The extent belongs to the IMPORTED target: in a game it is the window size, in an editor it is the
	// viewport panel's own size, so the aspect ratio / render area / scissor follow the target instead of
	// the window.
	const Maho::FRHIExtent2D      TargetExtent = RDG.GetTextureExtent(ColorHandle);
	Maho::IRenderService* const   RenderService = Render;
	const Maho::FRHIPipelineHandle PipelineHandle = Pipeline;
	const Maho::FRHIPipelineHandle BlendPipelineHandle = BlendPipeline;
	const Maho::FRHITextureHandle  WhiteTextureHandle = WhiteTexture;
	// Captured by VALUE into the execute body: the binding policy is the renderer's object, so a raw
	// pointer is only read here (a hot-unloaded MeshFeature.dll must not leave a dangling capture, and a
	// captured pointer to a renderer-owned factory cannot dangle while the renderer is running).
	const Maho::IVertexFactory* const Factory = VertexFactoryPtr;

	(void)RDG.AddPass("MeshFeature.DrawMeshes",
		[this, ColorHandle, DepthHandle, TargetExtent, RenderService, PipelineHandle, BlendPipelineHandle,
			WhiteTextureHandle, Factory](Maho::IRDGPassBuilder& Pass) -> Maho::FRDGExecuteFn
		{
			// Both targets are ALREADY in their attachment layouts because the clear pass wrote them
			// first: the RDG inserts no redundant barrier here, it only derives the load-op ordering.
			Pass.WriteTexture(ColorHandle, Maho::ERHITextureState::ColorAttachment);
			Pass.WriteTexture(DepthHandle, Maho::ERHITextureState::DepthStencilAttachment);

			return [this, ColorHandle, DepthHandle, TargetExtent, RenderService, PipelineHandle,
					   BlendPipelineHandle, WhiteTextureHandle,
					   Factory](const Maho::FRDGPassContext& Context)
			{
				Maho::ISceneMirror* Mirror = Maho::GetSceneMirror();
				if (Mirror == nullptr)
				{
					return;
				}

				// Immutable snapshot handoff: the renderer therefore always reads the NEWEST published
				// scene, never a frame-old copy.
				const std::shared_ptr<const Maho::FRenderSceneSnapshot> Snapshot =
					Mirror->AcquireLatestSnapshot();
				if (!Snapshot || Snapshot->Primitives.empty())
				{
					return;
				}
				if (TargetExtent.Width == 0 || TargetExtent.Height == 0)
				{
					return;
				}
				if (Context.Slot >= SlotCount)
				{
					return;
				}

				Maho::IRHICommandList& Commands = Context.CommandList;
				Maho::IRHI* const      Rhi      = Maho::GetRHI();
				if (Rhi == nullptr)
				{
					return;
				}

				// Aspect ratio belongs to the RENDER TARGET: derived every frame from the live extent.
				const float Aspect = static_cast<float>(TargetExtent.Width)
					/ static_cast<float>(TargetExtent.Height);
				const Maho::FRenderCamera& Camera = Snapshot->Camera;

				FSceneUniform Uniform{};
				Uniform.ViewProj = Maho::FMat4::Perspective(Camera.FovYRadians, Aspect, Camera.NearZ,
					Camera.FarZ)
					* Camera.ViewMatrix;
				Uniform.CameraPos = Maho::FVec4{ Camera.Position, 1.0f };

				const Maho::FVec3 ToLight = Maho::FVec3{ 0.35f, 0.85f, 0.40f }.Normalized();
				Uniform.LightDirectionAndAmbient = Maho::FVec4{ ToLight, 0.22f };

				// This slot's persistently mapped uniform buffer. `Render::BuildFrame` already waited the
				// slot's fence, so the previous frame that could read it has provably finished.
				const Maho::FRHIBufferHandle UniformBuffer = SceneUniformBuffers[Context.Slot];
				if (!UniformBuffer.IsValid())
				{
					return;
				}
				(void)Rhi->UploadBuffer(UniformBuffer,
					std::as_bytes(std::span<const FSceneUniform>(&Uniform, 1)));

				Maho::FRHIRenderingColorAttachment ColorAttachment{};
				ColorAttachment.Texture = Context.GetRHITexture(ColorHandle);
				ColorAttachment.LoadOp  = Maho::ERHILoadOp::Load; // the clear pass already cleared it
				ColorAttachment.StoreOp = Maho::ERHIStoreOp::Store;

				Maho::FRHIRenderingDepthAttachment DepthAttachment{};
				DepthAttachment.Texture = Context.GetRHITexture(DepthHandle);
				DepthAttachment.LoadOp  = Maho::ERHILoadOp::Load;
				DepthAttachment.StoreOp = Maho::ERHIStoreOp::Store;

				Maho::FRHIRenderingInfo RenderingInfo{};
				RenderingInfo.RenderArea = TargetExtent;
				RenderingInfo.ColorAttachments =
					std::span<const Maho::FRHIRenderingColorAttachment>(&ColorAttachment, 1);
				RenderingInfo.DepthAttachment = &DepthAttachment;

				Commands.BeginRendering(RenderingInfo);
				Commands.SetViewport(0.0f, 0.0f, static_cast<float>(TargetExtent.Width),
					static_cast<float>(TargetExtent.Height));
				Commands.SetScissor(0, 0, TargetExtent.Width, TargetExtent.Height);

				// TWO passes over the same list: opaque first, alpha-blended second. Blending is
				// order-dependent, so drawing translucent primitives in snapshot order would let a near
				// one be composited over a far one; splitting is the cheapest correct policy and it needs
				// no sort (each pass keeps the snapshot's stable order).
				for (int AlphaPass = 0; AlphaPass < 2; ++AlphaPass)
				{
					const bool bTransparent = (AlphaPass == 1);

					Maho::FRHIPipelineHandle PassPipeline = PipelineHandle;
					if (bTransparent)
					{
						if (!BlendPipelineHandle.IsValid())
						{
							continue;
						}
						PassPipeline = BlendPipelineHandle;
					}

					bool                      bPipelineBound = false;
					std::uint32_t             BoundMeshId    = Maho::KInvalidMeshId;
					Maho::FMeshGeometry       BoundMesh{};
					Maho::FRHITextureHandle   BoundTexture{};

					for (const Maho::FRenderPrimitive& Primitive : Snapshot->Primitives)
					{
						const bool bPrimitiveTransparent =
							Primitive.BaseColor.W < KAlphaBlendThreshold;
						if (bPrimitiveTransparent != bTransparent)
						{
							continue;
						}

						if (!bPipelineBound)
						{
							Commands.BindPipeline(PassPipeline);
							Commands.BindUniformBuffer(0, UniformBuffer);
							bPipelineBound = true;
						}

						if (Primitive.MeshId != BoundMeshId)
						{
							const Maho::FMeshGeometry Mesh =
								RenderService->GetMeshGeometry(Primitive.MeshId);
							if (!Mesh.IsValid())
							{
								BoundMeshId = Maho::KInvalidMeshId;
								continue;
							}
							// The FACTORY binds the streams and the index buffer, in the same compact
							// slots it laid the pipeline out with: this file never names a binding slot,
							// a stride or an offset any more.
							if (Factory == nullptr
								|| !Factory->BindStreams(Commands, Mesh,
									Maho::EVertexFactoryPassType::Default))
							{
								BoundMeshId = Maho::KInvalidMeshId;
								continue;
							}
							BoundMesh    = Mesh;
							BoundMeshId  = Primitive.MeshId;
						}
						if (!BoundMesh.IsValid())
						{
							continue;
						}

						// An INVALID albedo means "no texture": the 1x1 white fallback makes the sample
						// a multiply-by-one, so a pre-Step-3.1 scene is unchanged. Re-binding the same
						// handle is skipped -- the descriptor set is rebuilt per draw, so this is the only
						// place that decides whether the texture slot even needs to be dirty.
						const Maho::FRHITextureHandle EffectiveTexture =
							Primitive.AlbedoTexture.IsValid() ? Primitive.AlbedoTexture
															  : WhiteTextureHandle;
						if (EffectiveTexture != BoundTexture)
						{
							Commands.BindSampledTexture(KAlbedoTextureSlot, EffectiveTexture,
								Maho::ERHISamplerType::LinearRepeat);
							BoundTexture = EffectiveTexture;
						}

						FObjectPushConstants PushConstants{};
						PushConstants.Model     = Primitive.ObjectMatrix;
						PushConstants.BaseColor = Primitive.BaseColor;
						Commands.PushConstants(PassPipeline, 0, KObjectPushConstantBytes, &PushConstants);
						Commands.DrawIndexed(BoundMesh.IndexCount);
					}
				}

				Commands.EndRendering();
			};
		});
}

} // namespace

static constexpr const char* KMeshFeatureDependencies[] = { "Render", "RenderKit", "SceneMirror", nullptr };

MAHO_IMPLEMENT_MODULE(FMeshFeatureModule, "MeshFeature", KMeshFeatureDependencies)