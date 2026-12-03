/// @file
/// @brief Anonymous `MeshFeature.dll`: draws every primitive of the immutable `ISceneMirror` snapshot
///        with a directional Lambert + hemisphere ambient + Blinn-Phong shader.
///
/// Design constraints (M3 architecture red lines):
///   - An INDEPENDENT anonymous plugin (`Dependencies = { "Render", "SceneMirror" }`): it links NO
///     plugin `.lib` (only the header-only `*.Interfaces` targets), so `Render.dll` /
///     `SceneMirror.dll` / `RHI.dll` appear in no PE import table of it. It does not depend on `World`
///     at all any more: it consumes only the immutable `ISceneMirror` snapshot channel.
///   - It owns no task graph and no worker pool: `SetupPasses` contributes ONE pass to the host's flat
///     RDG. The RDG derives the `ColorAttachment` / `DepthStencilAttachment` transitions, so this file
///     never calls `IRHICommandList::TransitionTexture`.
///   - Per-slot uniform buffer (`ViewProj + CameraPos + LightDirectionAndAmbient`, 96 B) + 80 B push
///     constants (`Model + BaseColor`) stay inside the 128-byte Mobile push-constant floor.
///   - `FrontFace = Clockwise` because `IMath::Perspective` flips Y for Vulkan's Y-down NDC, which
///     mirrors screen-space winding of the outward-CCW built-in geometry; `CullMode = Back`.
///   - Full runtime hot-unplug/hot-plug: `Startup` registers with the renderer, `Shutdown` unregisters,
///     and `RegisterFeature` on a live renderer immediately builds this feature's GPU objects.

#include <Core/Base/TypeToken.h>
#include <Core/Module/Module.h>
#include <Log/ILog.h>
#include <Math/IMath.h>
#include <RHI/IRHI.h>
#include <Config/IConfig.h>

#include <cstdlib>
#include <GPUDriven/IGPUDriven.h>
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
/// `FMat4::Perspective` maps `-Z` view space onto Vulkan's `z in [0, 1]`, so the NEAR plane is row 2 itself
/// (not `row3 + row2`, which is the OpenGL `[-1, 1]` form) and the far plane is `row3 - row2`. Every plane is
/// normalized to `{xyz = unit normal, w = d}` with "inside" being `dot(n, p) + d >= 0`, which is exactly the
/// convention `FGPUDrivenViewDesc::FrustumPlanes` documents.
///
/// The plugin's cull kernel tests `dot(plane.xyz, center) + plane.w < -radius` per plane, so publishing SIX
/// ZERO planes (the old behaviour) silently disabled frustum culling for every device: a plane of all zeros
/// admits everything.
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

/// @brief The anonymous `MeshFeature` module: `IModule` + `IRenderFeature`.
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
	/// @brief P4.3: publish the mirrored primitives to `GPUDriven` and let the plugin render them.
	///
	/// The plugin owns the resident scene, the cull and the multi-draw; this project only supplies the
	/// per-frame instance list and the render targets. Returns `true` when the plugin handled the frame,
	/// in which case the feature's own draw is skipped (one renderer, not two).
	/// @brief `MAHO_GPU_DRIVEN` set (any value) asks for the plugin renderer: a CI hook, not a shipping path.
	///
	/// `_dupenv_s` instead of `getenv`: MSVC deprecates the latter, and this project builds warning-free.
	static bool IsGPUDrivenRequestedByEnvironment()
	{
		char*  Value = nullptr;
		size_t Length = 0;
		if (_dupenv_s(&Value, &Length, "MAHO_GPU_DRIVEN") != 0 || Value == nullptr)
		{
			return false;
		}
		free(Value);
		return true;
	}

	bool PublishToGPUDriven(const Maho::FRenderSceneSnapshot& Snapshot, Maho::IRenderService& RenderService,
		const Maho::FRHIExtent2D& TargetExtent)
	{
		Maho::IGPUDrivenService* Driven = Maho::GetGPUDriven();
		if (Driven == nullptr)
		{
			return false;
		}
		// The plugin has no device until a consumer initializes it: the PROJECT owns the capacity decision
		// (it knows its scene), so the first published frame is what brings the pipeline up.
		if (!Driven->IsInitialized() && !Driven->Initialize(131072u, 512u))
		{
			return false;
		}

		// The builtin cube is registered once: the plugin keeps its own quantized pool, so a scene of N
		// cubes costs ONE pool upload and N x 112 B of instance data.
		if (!bCubeRegistered)
		{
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
			MeshDesc.DebugName = "BuiltinCube";
			CubeMeshId         = Driven->RegisterMesh(MeshDesc);
			if (CubeMeshId == Maho::KGPUDrivenInvalidMeshId)
			{
				return false;
			}
			bCubeRegistered = true;
		}

		std::vector<Maho::FGPUDrivenInstanceDesc> Instances;
		Instances.reserve(Snapshot.Primitives.size());
		for (const Maho::FRenderPrimitive& Primitive : Snapshot.Primitives)
		{
			Maho::FGPUDrivenInstanceDesc Instance{};
			Instance.MeshId       = CubeMeshId;
			Instance.Model        = Primitive.ObjectMatrix;
			Instance.Tint         = Primitive.BaseColor;
			Instance.BoundsCenter = Maho::FVec3{ Primitive.ObjectMatrix.At(3, 0),
				Primitive.ObjectMatrix.At(3, 1), Primitive.ObjectMatrix.At(3, 2) };
			// The builtin cube's half-DIAGONAL times the transform's own scale: a bound that ignores the
			// scale culls a 10x prop while it still covers the screen (and over-bounds a shrunk one).
			Instance.BoundsRadius = 0.87f * MaxBasisLength(Primitive.ObjectMatrix);
			Instance.Bucket       = 0;
			Instance.UserData     = Primitive.EntityIndex;
			Instances.push_back(Instance);
		}

		// INCREMENTAL publish. `SetInstances` is the level-load path: it republishes the whole table, which
		// resets every ring slot's resident scene. A steady frame that moved ten objects must instead publish
		// ten rows, so the GPU scene keeps its residency and the scatter uploads 10 x 128 B instead of
		// 100k x 112 B. The count and the per-entry comparison decide which path this frame takes.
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

		// The plugin draws into the SAME targets the feature would have used, so a project swaps renderers
		// by flipping one CVar instead of rewiring its frame graph.
		// The plugin takes a flat view description (its cull shader reads the planes, the draw shader the
		// view-projection), so the project supplies both instead of handing over a camera object.
		const float Aspect = (TargetExtent.Height == 0u) ? 1.0f
			: static_cast<float>(TargetExtent.Width) / static_cast<float>(TargetExtent.Height);
		Maho::FGPUDrivenViewDesc View{};
		View.ViewProj = Maho::FMat4::Perspective(Snapshot.Camera.FovYRadians, Aspect,
			Snapshot.Camera.NearZ, Snapshot.Camera.FarZ) * Snapshot.Camera.ViewMatrix;
		// The six inward planes the cull kernel tests. Publishing zeros (the previous behaviour) meant the
		// plugin could never reject anything by frustum, so half the pipeline's culling was dead on arrival.
		ExtractFrustumPlanes(View.ViewProj, View.FrustumPlanes);
		View.CameraPos       = Snapshot.Camera.Position;
		View.ColorTargetName = Maho::KRTScene3DColor;
		View.DepthTargetName = Maho::KRTScene3DDepth;
		Driven->SetView(View);
		if (!bPublishedOnce)
		{
			bPublishedOnce = true;
			MAHO_LOG_WARN("MeshFeature",
				"GPU-Driven took the frame: {} instances published to the plugin", Instances.size());
		}
		(void)RenderService;
		return true;
	}

	void SetupPasses(Maho::IRDGBuilder& RDG, const Maho::FFrameAdvance& Adv) override;

private:
	/// @brief Creates the two graphics pipelines from the compiled SPIR-V + the standard factory.
	///
	/// Called from `InitializeResources` AND lazily from `SetupPasses`: a feature is initialized while the
	/// renderer starts, which is BEFORE `RenderKit::Initialize` uploads the built-in meshes / registers
	/// the standard factory. A missing geometry therefore DEFERS the pipeline instead of failing the
	/// feature -- the first frame after the kit came up creates it.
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
	/// @brief P4.3: the builtin cube in the GPUDriven pool, and whether it is registered yet.
	std::uint32_t                             CubeMeshId      = Maho::KGPUDrivenInvalidMeshId;
	bool                                      bCubeRegistered = false;
	/// @brief One-shot: the first published frame logs the hand-off, so a headless run can prove it.
	bool                                      bPublishedOnce = false;
	bool                                      bCvarProbeLogged = false;
	/// @brief Last frame's published instance list (the incremental-publish comparison baseline).
	std::vector<Maho::FGPUDrivenInstanceDesc> LastPublishedInstances;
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
	PipelineDesc.DepthCompareOp      = Maho::ERHICompareOp::Less;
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
	Pipeline        = {};
	BlendPipeline   = {};
	VertexSpirv.clear();
	FragmentSpirv.clear();
	SlotCount       = 0;
	bResourcesReady = false;
	Render          = nullptr;
	RHI             = nullptr;
	VertexFactoryPtr = nullptr;
	// The published baseline belongs to the plugin's instance table, which a re-plug starts from scratch.
	LastPublishedInstances.clear();
}

void FMeshFeatureModule::SetupPasses(Maho::IRDGBuilder& RDG, const Maho::FFrameAdvance& Adv)
{
	(void)Adv;

	if (!bResourcesReady || Render == nullptr)
	{
		return;
	}

	// ---- P4.3: opt-in GPU-Driven rendering ------------------------------------------------
	//
	// `r.GPUDriven.Instances` (default 0) swaps the static-mesh renderer for the plugin: same targets, same
	// camera, one line of state. Default OFF so a project never changes behaviour by merely linking the
	// plugin -- that is what makes the switch safe to ship.
	Maho::ICVarRegistry* CVars = Maho::GetCVarRegistry();
	if (!bCvarProbeLogged)
	{
		bCvarProbeLogged = true;
		MAHO_LOG_WARN("MeshFeature", "GPUDriven switch probe: cvarRegistry={} plugin={}",
			CVars != nullptr, Maho::GetGPUDriven() != nullptr);
	}
	if (CVars != nullptr)
	{
		if (CVars->Find("r.GPUDriven.Instances") == nullptr)
		{
			(void)CVars->RegisterBool("r.GPUDriven.Instances", false,
				"Render static meshes through the GPU-Driven plugin instead of MeshFeature");
		}
		if (Maho::IConsoleVariable* Var = CVars->Find("r.GPUDriven.Instances"))
		{
			// `MAHO_GPU_DRIVEN=1` is the headless test hook: a CI run can switch renderers without editing
			// the project ini, and the CVar stays the shipping switch.
			const bool bRequested = Var->GetBool() || IsGPUDrivenRequestedByEnvironment();
			if (bRequested)
			{
				bool bHandedOff = false;
				if (Maho::ISceneMirror* LocalMirror = Maho::GetSceneMirror())
				{
					if (const std::shared_ptr<const Maho::FRenderSceneSnapshot> Snapshot =
							LocalMirror->AcquireLatestSnapshot())
					{
						bHandedOff = PublishToGPUDriven(*Snapshot, *Render,
							RDG.GetTextureExtent(RDG.ImportRenderTarget(Maho::KRTScene3DColor)));
					}
				}
				// Only skip our own draw when the plugin REALLY took the frame: returning unconditionally
				// would leave the target empty whenever the plugin is missing or not initialized.
				if (bHandedOff)
				{
					return;
				}
			}
		}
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

				// Immutable snapshot handoff: an atomic `shared_ptr<const T>` publish, so no lock and no
				// tearing. The renderer therefore always reads the NEWEST published scene.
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
							BoundMesh   = Mesh;
							BoundMeshId = Primitive.MeshId;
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